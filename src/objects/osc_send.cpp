/**
 * @file osc_send.cpp
 * @brief gr.osc.send - build and send Open Sound Control messages over UDP.
 *
 * [gr.osc.send <host> <port>]
 *
 * The object shows the destination, the address and the arguments. Click the address line to pick one of the
 * addresses already seen on the network (with its type tags and last values), click SEND (or bang) to send, click
 * BCAST to send to the broadcast address and to the extra targets as well.
 *
 * The network button switches sending on and off; the port is dragged vertically or typed after a click.
 *
 * Messages: on [0|1], off, toggle, edit (types the port), host <name>, port <n>, address <s> (or addr), args <text>, send (or bang),
 *   send <addr> <args...>, bcast 0|1, bcastaddr <ip>, target <host> <port>, cleartargets, bundle 0|1,
 *   delay <ms>, rate <ms>, use <addr> (takes the address and the last values from the catalog), state, clear,
 *   dark 0|1, theme <name>.
 * Outlet 0 (control): sent <bytes> <where>, error <text>, state <host> <port> <address> <bcast>, args <text>.
 */

#include "gramsci.hpp"
#include "gr_osc_hub.h"
#include "gr_oscui.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace oh = gramsci::oschub;
namespace osc = gramsci::osc;
namespace ui = gramsci::oscui;

class GrOscSend : public gramsci::Object<GrOscSend> {
public:
    using Base = gramsci::Object<GrOscSend>;
    using Base::hdr;
    using Base::repaint;
    using Base::stateMutex;
    using Base::width;
    using Base::height;
    using Base::useTheme;
    using PropertyBuilder = typename Base::PropertyBuilder;
    using StateWriter = typename Base::StateWriter;
    using Atoms = typename Base::Atoms;

    static constexpr const char* kObj = "gr.osc.send";
    static constexpr float kHeight = 100.0f;
    static constexpr float kRowH = 14.0f;

    static constexpr bool followsDefaultTheme() { return true; }
    static constexpr bool keepsByDefault() { return true; }

    std::string host = "127.0.0.1", address = "/gr/test";
    int port = 9000;
    std::string args_text = "0.5";
    bool bcast = false;
    std::string bcastaddr = "255.255.255.255";
    bool bundle = false;
    float delay_ms = 0.0f, rate_ms = 0.0f;
    std::vector<std::pair<std::string, int>> targets;

    bool dark = true;
    gramsci::Color c_bg, c_field, c_border, c_text, c_dim, c_accent, c_on, c_btn, c_warn, c_led;

    // UI
    bool picking = false;
    int pick_hover = -1, pick_scroll = 0;
    std::vector<oh::Entry> entries;
    double last_ok = -10.0, last_err = -10.0;
    int last_bytes = 0;
    std::string last_error, last_where;
    double last_time = 0.0;
    ui::PortBox<GrOscSend> port_box;
    gramsci::theme::Theme colors;
    bool on = true;
    t_clock* decay_clock = nullptr;

    ~GrOscSend() {
        if (decay_clock) clock_free(decay_clock);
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
        c_on = t.accent;
        c_btn = t.raised;
        c_warn = t.rec;
        c_led = t.led;
    }

    void applyOwnPalette(bool isDark) {
        dark = isDark;
        if (const gramsci::theme::Theme* t = gramsci::theme::builtin(isDark ? "dark" : "light")) onTheme(*t);
    }

    void setOn(bool want) {
        on = want;
        last_error.clear();
        last_ok = last_err = -10.0;
        repaint(gramsci::LAYER_ALL);
    }

    // used by the port box
    int portValue() const { return port; }
    void applyPort(int p) { port = std::clamp(p, 1, 65535); }
    void onInlet(int id, t_symbol*, int argc, t_atom* argv) { port_box.onInlet(id, argc, argv); }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        host = p.getString("host", p.getPositionalString(0, "127.0.0.1"));
        port = std::clamp(static_cast<int>(p.getFloat("port", p.getPositionalFloat(1, 9000.0f))), 1, 65535);
        address = p.getString("address addr", "/gr/test");
        args_text = p.getText("args", "0.5");
        bcast = p.getBool("bcast broadcast", false);
        bcastaddr = p.getString("bcastaddr", "255.255.255.255");
        bundle = p.getBool("bundle", false);
        delay_ms = std::max(0.0f, p.getFloat("delay", 0.0f));
        rate_ms = std::max(0.0f, p.getFloat("rate", 0.0f));
        dark = p.getBool("dark", true) && !p.getBool("light", false);
        applyOwnPalette(dark);
        useTheme(p);
        on = p.getBool("on", true);
        port_box.init(this, 1);

        createDspOutlets(0, 1);
        hdr.inlets = 1;
        setResizable(true, 340, static_cast<int>(kHeight), false);
        setSize(std::max(340.0f, p.getFloat("width w", 380.0f)), kHeight);
        setGuiFps(15.0f);
        keepWithPatch(p);
        decay_clock = clock_new(this, reinterpret_cast<t_method>(&GrOscSend::onDecayTick));
        clock_delay(decay_clock, 120.0);
    }

    static void onDecayTick(GrOscSend* self) {
        gramsci::StateLock lk(self->stateMutex());
        const double now = oh::nowSeconds();
        if (now - self->last_ok < 0.6 || now - self->last_err < 0.9) self->repaint(gramsci::LAYER_MAIN);
        clock_delay(self->decay_clock, 120.0);
    }

    // ------------------------------------------------------------------ arguments
    static bool isTypeWord(const std::string& w) {
        return w.size() == 1 && std::string("ifsdhbTFN").find(w[0]) != std::string::npos;
    }

    static bool takesValue(char t) {
        return t == 'i' || t == 'f' || t == 's' || t == 'd' || t == 'h' || t == 'b';
    }

    static int hexDigit(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    // Typed text: i/f/s/d/h/b followed by a value, T/F/N alone, bare numbers become floats, bare words strings.
    static bool parseArgs(const std::string& text, std::vector<osc::Arg>& out, std::string& err) {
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
                            if (hi < 0 || lo < 0) { err = "bad hex in blob: " + v; return false; }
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

    // wall clock as an OSC timetag (seconds since 1900, 32.32 fixed point)
    static uint64_t oscTimetag(double extraSeconds) {
        using namespace std::chrono;
        const double unixNow = duration<double>(system_clock::now().time_since_epoch()).count() + extraSeconds;
        const double ntp = unixNow + 2208988800.0;
        const uint64_t sec = static_cast<uint64_t>(ntp);
        const uint64_t frac = static_cast<uint64_t>((ntp - static_cast<double>(sec)) * 4294967296.0);
        return (sec << 32) | (frac & 0xffffffffULL);
    }

    // ------------------------------------------------------------------ sending
    void send(const std::string& addr_override, const std::string& args_override, bool args_given = false) {
        if (!on) return;                              // switched off: nothing goes out
        std::string addr = addr_override.empty() ? address : addr_override;
        if (addr.empty() || addr[0] != '/') {
            fail("the address must start with /");
            return;
        }
        std::vector<osc::Arg> args;
        std::string err;
        if (!parseArgs(args_given ? args_override : args_text, args, err)) {
            fail(err);
            return;
        }
        const double now = oh::nowSeconds();
        if (rate_ms > 0.0f && now - last_time < 0.001 * rate_ms) return;
        last_time = now;

        const uint64_t tag = bundle ? (delay_ms > 0.0f ? oscTimetag(0.001 * delay_ms) : 1ULL) : 0ULL;
        auto* hub = oh::hub();
        auto send_one = [&](const std::string& h, int prt) {
            std::string e;
            const int n = hub->send(h, prt, addr, args, e, tag);
            if (n > 0) {
                last_bytes = n;
                last_ok = now;
                last_where = h + ":" + std::to_string(prt);
                emitSent(n, last_where);
            } else {
                fail(e.empty() ? "send failed" : e);
            }
        };
        if (bcast) {
            send_one(bcastaddr, port);
            for (auto& t : targets) send_one(t.first, t.second);
        } else {
            send_one(host, port);
            for (auto& t : targets) send_one(t.first, t.second);
        }
        repaint(gramsci::LAYER_ALL);
    }

    void fail(const std::string& why) {
        last_error = why;
        last_err = oh::nowSeconds();
        pd_error(&hdr.pd, "[%s] %s", kObj, why.c_str());
        emitError(why);
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { send("", ""); }
    void onFloat(int, float) {}

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "send") {
            if (argc == 0) { send("", ""); return; }
            std::string addr = address;
            int start = 0;
            if (argc > 0 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol->s_name[0] == '/') {
                addr = argv[0].a_w.w_symbol->s_name;
                start = 1;
            }
            send(addr, atomsText(start, argc, argv), true);
            return;
        }
        if (sel == "use") {
            if (argc > 0 && argv[0].a_type == A_SYMBOL) {
                address = argv[0].a_w.w_symbol->s_name;
                for (auto& e : oh::hub()->catalog()) {
                    if (e.address == address) {
                        args_text = oh::summary(e.last);
                        break;
                    }
                }
                repaint(gramsci::LAYER_ALL);
            }
            return;
        }
        if (!setParam(sel, argc, argv)) pd_error(&hdr.pd, "[%s] unknown message: %s", kObj, sel.c_str());
    }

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

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        const std::string text = gramsci::atomsToText(argc, argv);
        if (sel == "host") host = text.empty() ? "127.0.0.1" : text;
        else if (sel == "port") { port_box.cancel(); applyPort(static_cast<int>(num(static_cast<float>(port)))); }
        else if (sel == "on") setOn(num(1.0f) != 0.0f);
        else if (sel == "off") setOn(false);
        else if (sel == "toggle") setOn(!on);
        else if (sel == "edit") port_box.startTyping();
        else if (sel == "address" || sel == "addr") address = text;
        else if (sel == "args") args_text = text;
        else if (sel == "bcast" || sel == "broadcast") bcast = num(bcast ? 1.0f : 0.0f) != 0.0f;
        else if (sel == "bcastaddr") bcastaddr = text;
        else if (sel == "bundle") bundle = num(bundle ? 1.0f : 0.0f) != 0.0f;
        else if (sel == "delay") delay_ms = std::max(0.0f, num(delay_ms));
        else if (sel == "rate") rate_ms = std::max(0.0f, num(rate_ms));
        else if (sel == "target") {
            if (argc >= 2) {
                const std::string h = gramsci::atomsToText(1, argv);
                const int p = static_cast<int>(atom_getfloat(&argv[1]));
                addTarget(h, p);
            } else if (argc == 1 && argv[0].a_type == A_SYMBOL) {
                const std::string one = argv[0].a_w.w_symbol->s_name;
                const size_t c = one.rfind(':');
                if (c != std::string::npos) addTarget(one.substr(0, c), std::atoi(one.c_str() + c + 1));
            }
        }
        else if (sel == "cleartargets") targets.clear();
        else if (sel == "clear") { last_error.clear(); last_where.clear(); last_bytes = 0; last_ok = last_err = -10.0; }
        else if (sel == "state") { emitState(); return true; }
        else if (sel == "dark") { applyOwnPalette(num(1.0f) != 0.0f); clearThemeName(); }
        else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    void addTarget(const std::string& h, int p) {
        if (h.empty()) return;
        targets.emplace_back(h, std::clamp(p, 1, 65535));
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("Destination");
        b.addBool("Active", "on", on);
        b.addText("Host", "host", host.c_str());
        b.addInt("Port", "port", port, 1, 65535);
        b.addBool("Broadcast", "bcast", bcast);
        b.addText("Broadcast address", "bcastaddr", bcastaddr.c_str());
        b.section("Message");
        b.addText("Address", "address", address.c_str());
        b.addText("Arguments", "args", args_text.c_str());
        b.section("Timing");
        b.addBool("Bundle", "bundle", bundle);
        b.addFloat("Bundle delay (ms)", "delay", delay_ms, 0.0f, 60000.0f);
        b.addFloat("Minimum interval (ms)", "rate", rate_ms, 0.0f, 60000.0f);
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
        w.msg("host", Atoms().s(host));
        w.msg("port", {static_cast<float>(port)});
        w.msg("address", Atoms().s(address));
        w.msg("args", Atoms().s(args_text));
        w.msg("bcast", {bcast ? 1.0f : 0.0f});
        w.msg("bcastaddr", Atoms().s(bcastaddr));
        w.msg("bundle", {bundle ? 1.0f : 0.0f});
        w.msg("delay", {delay_ms});
        w.msg("rate", {rate_ms});
        for (auto& t : targets) w.msg("target", Atoms().s(t.first).f(static_cast<float>(t.second)));
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s ? s : "", argc, argv); }
    void presetOutput() { emitState(); }

    // ------------------------------------------------------------------ output
    int ctrlOutlet() const { return 0; }

    void emitSent(int bytes, const std::string& where) {
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<float>(bytes));
        SETSYMBOL(&a[1], gensym(where.c_str()));
        outletAnything(ctrlOutlet(), gensym("sent"), 2, a);
    }
    void emitError(const std::string& why) {
        t_atom a;
        SETSYMBOL(&a, gensym(why.c_str()));
        outletAnything(ctrlOutlet(), gensym("error"), 1, &a);
    }
    void emitState() {
        t_atom a[4];
        SETSYMBOL(&a[0], gensym(host.c_str()));
        SETFLOAT(&a[1], static_cast<float>(port));
        SETSYMBOL(&a[2], gensym(address.empty() ? "/" : address.c_str()));
        SETFLOAT(&a[3], bcast ? 1.0f : 0.0f);
        outletAnything(ctrlOutlet(), gensym("state"), 4, a);
        t_atom b;
        SETSYMBOL(&b, gensym(args_text.c_str()));
        outletAnything(ctrlOutlet(), gensym("args"), 1, &b);
        t_atom c;
        SETFLOAT(&c, on ? 1.0f : 0.0f);
        outletAnything(ctrlOutlet(), gensym("on"), 1, &c);
    }

    // ------------------------------------------------------------------ picker
    void refreshEntries() {
        entries = oh::hub()->catalog();
        if (pick_hover >= static_cast<int>(entries.size())) pick_hover = -1;
        pick_scroll = std::clamp(pick_scroll, 0, std::max(0, static_cast<int>(entries.size()) - pickerRows()));
    }
    int pickerRows() const {
        return std::max(1, static_cast<int>((static_cast<float>(height()) - 28.0f) / kRowH));
    }
    float pickerTop() const { return 24.0f; }

    void choose(int idx) {
        if (idx < 0 || idx >= static_cast<int>(entries.size())) return;
        address = entries[static_cast<size_t>(idx)].address;
        if (!entries[static_cast<size_t>(idx)].last.empty()) args_text = oh::summary(entries[static_cast<size_t>(idx)].last);
        oh::hub()->setSelected(address);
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
        char buf[160];

        const double now = oh::nowSeconds();
        const bool ok = now - last_ok < 0.35;
        g.setColor(ok ? c_led : (now - last_err < 0.8 ? c_warn : c_border));
        g.fillEllipse(W - 16.0f, cy - 3.5f, 7.0f, 7.0f);

        // row 1: on / off, host, port, SEND, BCAST
        const float bw = 64.0f, bh = ui::kBoxH;
        const float bx = W - 8.0f - bw, sx = bx - 8.0f - bw, by = 26.0f;
        const float px = sx - ui::kPortW - 6.0f;
        const float hx = 8.0f + ui::kButtonW + 6.0f;
        ui::drawNetButton(g, colors, 8.0f, by, on, now - last_err < 0.8);
        g.setColor(c_dim);
        this->drawTextCY(g, "host", hx, 36.0f, 24.0f, 7.0f);
        g.setColor(on ? c_text : c_dim);
        this->drawTextCY(g, host, hx + 26.0f, 36.0f, std::max(20.0f, px - hx - 30.0f), fs);

        g.setColor(c_field);
        g.fillRoundedRect(px, by, ui::kPortW, bh, 4.0f);
        g.setColor(port_box.active() ? c_accent : c_border);
        g.strokeRoundedRect(px, by, ui::kPortW, bh, 4.0f, 1.0f);
        g.setColor(on || port_box.active() ? c_text : c_dim);
        this->drawTextCY(g, port_box.text(), px + 6.0f, by + bh * 0.5f, ui::kPortW - 8.0f, fs);

        g.setColor(bcast ? c_on : c_btn);
        g.fillRoundedRect(bx, by, bw, bh, 4.0f);
        g.setColor(bcast ? c_bg : c_dim);
        this->drawTextCY(g, "BCAST", bx + 7.0f, by + bh * 0.5f, bw - 12.0f, fs - 1.0f);

        g.setColor(on ? c_accent : c_btn);
        g.fillRoundedRect(sx, by, bw, bh, 4.0f);
        g.setColor(on ? c_bg : c_dim);
        this->drawTextCY(g, "SEND", sx + 12.0f, by + bh * 0.5f, bw - 18.0f, fs);

        // row 2: address (picker) and arguments
        g.setColor(c_dim);
        this->drawTextCY(g, "addr", 8.0f, 57.0f, 26.0f, 7.0f);
        g.setColor(c_accent);
        this->drawTextCY(g, address, 36.0f, 59.0f, W - 70.0f, fs + 1.0f);
        g.setColor(c_dim);
        this->drawTextCY(g, "v", W - 20.0f, 59.0f, 12.0f, fs);

        std::string at = "args  " + args_text;
        g.setColor(c_text);
        this->drawTextCY(g, at, 8.0f, 79.0f, W - 16.0f, fs);
        if (bundle) {
            std::snprintf(buf, sizeof buf, "bundle%s", delay_ms > 0.0f ? " +delay" : "");
            g.setColor(c_dim);
            this->drawTextCY(g, buf, W - 110.0f, 79.0f, 100.0f, 7.0f);
        }
        if (!last_error.empty() && now - last_err < 2.0) {
            g.setColor(c_warn);
            this->drawTextCY(g, last_error, 8.0f, H - 8.0f, W - 16.0f, 7.0f);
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
            this->drawTextCY(g, "no addresses seen yet (listen on a port)", x + 8.0f, top + 14.0f, w - 16.0f, 8.0f);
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
            this->drawTextCY(g, e.address, x + 6.0f, ry + rowH * 0.5f, w * 0.50f, 8.0f);
            g.setColor(c_dim);
            this->drawTextCY(g, e.types, x + 6.0f + w * 0.52f, ry + rowH * 0.5f, 42.0f, 8.0f);
            const std::string sum = oh::summary(e.last);
            this->drawTextCY(g, sum, x + 6.0f + w * 0.64f, ry + rowH * 0.5f, w * 0.34f, 8.0f);
        }
        // scroll marks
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
    void mousePressed(float x, float y, int, int) {
        const float W = static_cast<float>(width());
        if (picking) {
            const float top = pickerTop();
            const int rows = pickerRows();
            if (y >= top && y < top + kRowH * rows + 6.0f) {
                if (x > W - 26.0f) {                        // scroll arrows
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
        const float bw = 64.0f;
        const float bx = W - 8.0f - bw, sx = bx - 8.0f - bw, px = sx - ui::kPortW - 6.0f;
        const bool on_port = y >= 24.0f && y < 50.0f && x >= px && x < sx - 2.0f;
        if (port_box.typing() && !on_port) port_box.confirm();
        if (y >= 24.0f && y < 50.0f) {
            if (x < 8.0f + ui::kButtonW + 3.0f) { setOn(!on); return; }
            if (x >= bx) { bcast = !bcast; repaint(gramsci::LAYER_ALL); return; }
            if (x >= sx) { send("", ""); return; }
            if (on_port) { port_box.press(y); return; }
        }
        if (y >= 50.0f && y < 70.0f) {
            entries = oh::hub()->catalog();
            pick_scroll = 0;
            pick_hover = -1;
            picking = true;
            repaint(gramsci::LAYER_ALL);
        }
    }

    void mouseDragged(float, float y, float, float, int mods) { port_box.drag(y, mods); }
    void mouseReleased(float, float, int) { port_box.release(); }

    void mouseMoved(float x, float y, int) {
        if (!picking) return;
        const float top = pickerTop();
        int h = -1;
        if (y >= top + 3.0f && y < top + 3.0f + kRowH * pickerRows()) {
            const int idx = pick_scroll + static_cast<int>((y - top - 3.0f) / kRowH);
            if (idx >= 0 && idx < static_cast<int>(entries.size()) && x < width() - 26.0f) h = idx;
        }
        if (h != pick_hover) { pick_hover = h; repaint(gramsci::LAYER_MAIN); }
    }
};

extern "C" void setup_gr0x2eosc0x2esend(void) {
    GrOscSend::registerClass("gr.osc.send", false, CLASS_DEFAULT);
}
extern "C" void setup_gr0x2eosc0x2esend0x7e(void) { setup_gr0x2eosc0x2esend(); }
