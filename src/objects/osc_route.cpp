/**
 * @file osc_route.cpp
 * @brief gr.osc.route - route whole OSC addresses to one outlet per slot, without stacking [route] objects.
 *
 * [gr.osc.route <slots>]
 *
 * Each slot has an address or pattern, its own match mode and its own value outlet. On the object: a click on the
 * address types it, a click on the mode changes it, and the arrow opens the list of the addresses seen (and of the
 * groups they form). The control outlet carries the full message; a bang says that nothing matched.
 * With @port > 0 the object listens on the shared hub and routes by itself; with @port 0 (the default) it routes
 * the messages that arrive on its inlet: outlet 1 of a gr.osc.receive (`address <addr> <types> <values...>`),
 * `/addr <values...>` or `msg <addr> <values...>`. Outlet 0 of a receive carries no address and cannot be routed.
 *
 * Messages: port <n> (or udp <n>), edit <slot>, addr <slot> <address|pattern>, match <slot> exact|prefix|osc, slots <n>, follow 0|1,
 *   msg <address> <values...>, clear, state, dark 0|1, theme <name>.
 * Outlets: 0 .. slots-1 values of each slot (list, bang when empty), slots the control
 *   address <slot> <addr> <types> <values...>, slots+1 a bang for unmatched messages.
 */

#include "gramsci.hpp"
#include "gr_osc_hub.h"
#include "gr_oscui.h"

#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace oh = gramsci::oschub;
namespace osc = gramsci::osc;

class GrOscRoute : public gramsci::Object<GrOscRoute> {
public:
    using Base = gramsci::Object<GrOscRoute>;
    using Base::hdr;
    using Base::repaint;
    using Base::stateMutex;
    using Base::width;
    using Base::height;
    using Base::useTheme;
    using PropertyBuilder = typename Base::PropertyBuilder;
    using StateWriter = typename Base::StateWriter;
    using Atoms = typename Base::Atoms;

    static constexpr const char* kObj = "gr.osc.route";
    static constexpr float kHeader = 17.0f;
    bool expanded = true;
    static constexpr float kRowH = 18.0f;
    static constexpr float kPickRow = 14.0f;
    static constexpr int kPickRows = 14;           // the object grows to show this many while the list is open
    static constexpr float kModeX = 186.0f, kArrowX = 204.0f;     // from the right edge
    static constexpr int kMaxSeen = 512;
    static constexpr int kMaxSlots = 16;
    static constexpr int kMinSlots = 2;

    static constexpr bool followsDefaultTheme() { return true; }
    static constexpr bool keepsByDefault() { return true; }

    struct Slot {
        std::string addr;
        int mode = 2;                       // 0 exact, 1 prefix, 2 osc
        std::string types, last;
        double last_time = -10.0;
        uint64_t count = 0;
    };

    int created = 4, nslots = 4, port = 0;
    bool follow = false;
    std::vector<Slot> slots;
    int selected = -1;
    uint64_t unmatched = 0, matched = 0;
    uint64_t last_sel_version = 0;

    std::shared_ptr<oh::Port> port_obj;
    std::shared_ptr<oh::Sub> sub;
    std::string listen_error;

    bool dark = true;
    gramsci::Color c_bg, c_header, c_field, c_border, c_text, c_dim, c_accent, c_btn, c_warn, c_led;

    // UI
    bool picking = false;
    int pick_hover = -1, pick_scroll = 0;
    struct Choice { std::string label, address, types; int mode; };
    std::vector<Choice> choices;
    std::map<std::string, std::string> seen;       // addresses that came to the inlet, with their typetags
    gramsci::oscui::TextBox<GrOscRoute> edit_box;
    bool bare_warned = false;
    double bare_time = -10.0;
    bool dragging_port = false;
    float drag_y = 0.0f;
    int drag_port = 0;
    t_clock* poll_clock = nullptr;
    t_clock* decay_clock = nullptr;

    ~GrOscRoute() {
        if (poll_clock) clock_free(poll_clock);
        if (decay_clock) clock_free(decay_clock);
        closePort();
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.surface;
        c_header = gramsci::Color::lerp(t.surface, t.well, 0.35f);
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
        if (p <= 0) return;
        std::string err;
        port_obj = oh::hub()->listen(p, err);
        if (!port_obj) {
            listen_error = err.empty() ? "cannot listen" : err;
            pd_error(&hdr.pd, "[%s] %s", kObj, listen_error.c_str());
            return;
        }
        sub = oh::hub()->subscribe(port_obj, 10);
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        created = std::clamp(static_cast<int>(p.getFloat("slots n", p.getPositionalFloat(0, 4.0f))), kMinSlots, kMaxSlots);
        nslots = created;
        slots.assign(static_cast<size_t>(created), Slot());
        const auto& pos = p.positional();
        for (size_t i = 1; i < pos.size() && i <= static_cast<size_t>(created); ++i) slots[i - 1].addr = pos[i].raw;

        port = std::clamp(static_cast<int>(p.getFloat("port", 0.0f)), 0, 65535);
        follow = p.getBool("follow", false);
        dark = p.getBool("dark", true) && !p.getBool("light", false);
        applyOwnPalette(dark);
        useTheme(p);

        createDspOutlets(0, created + 2);
        hdr.inlets = 1;
        setResizable(false);
        const float w = std::max(300.0f, p.getFloat("width w", 380.0f));
        setSize(w, kHeader + kRowH * nslots + 4.0f);
        setGuiFps(15.0f);
        keepWithPatch(p);
        openPort(port);
        edit_box.init(this);
        last_sel_version = oh::hub()->selectionVersion();
        poll_clock = clock_new(this, reinterpret_cast<t_method>(&GrOscRoute::onPollTick));
        decay_clock = clock_new(this, reinterpret_cast<t_method>(&GrOscRoute::onDecayTick));
        clock_delay(poll_clock, 30.0);
        clock_delay(decay_clock, 120.0);
    }

    void updateSize() {
        if (!expanded) { setSize(static_cast<float>(width()), kHeader); return; }
        const float rows = kHeader + kRowH * nslots + 4.0f;
        const float list = kHeader + kPickRow * std::clamp(static_cast<int>(choices.size()), 1, kPickRows) + 10.0f;
        setSize(static_cast<float>(width()), picking ? std::max(rows, list) : rows);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) { edit_box.onInlet(id, argc, argv); }

    // what was typed on a row; a trailing / means "everything below"
    void applyText(int i, const std::string& t) {
        if (i < 0 || i >= created) return;
        Slot& s = slots[static_cast<size_t>(i)];
        s.addr = (t == "/" || t.empty()) ? std::string() : t;
        if (s.addr.size() > 1 && s.addr.back() == '/') s.mode = 1;
        if (!s.addr.empty()) oh::hub()->setSelected(s.addr);
        repaint(gramsci::LAYER_ALL);
    }

    static void onPollTick(GrOscRoute* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->refreshFollow();
        oh::Message m;
        while (self->sub && self->sub->pop(m)) self->routeMessage(m.address, m.args, osc::typeTags(m));
        clock_delay(self->poll_clock, 30.0);
    }

    static void onDecayTick(GrOscRoute* self) {
        gramsci::StateLock lk(self->stateMutex());
        const double now = oh::nowSeconds();
        bool dirty = false;
        for (int i = 0; i < self->nslots; ++i)
            if (now - self->slots[static_cast<size_t>(i)].last_time < 1.0) dirty = true;
        if (dirty) self->repaint(gramsci::LAYER_MAIN);
        clock_delay(self->decay_clock, 120.0);
    }

    void refreshFollow() {
        if (!follow) return;
        auto* hub = oh::hub();
        const uint64_t v = hub->selectionVersion();
        if (v == last_sel_version) return;
        last_sel_version = v;
        const std::string s = hub->selected();
        if (s.empty()) return;
        const int i = selected >= 0 ? selected : 0;
        if (i >= 0 && i < nslots) {
            slots[static_cast<size_t>(i)].addr = s;
            repaint(gramsci::LAYER_ALL);
        }
    }

    // ------------------------------------------------------------------ routing
    bool slotMatches(const Slot& s, const std::string& a) const {
        if (s.addr.empty()) return false;
        switch (s.mode) {
            case 0: return a == s.addr;
            case 1: {
                std::string p = s.addr;
                while (!p.empty() && p.back() == '*') p.pop_back();
                return a.rfind(p, 0) == 0;
            }
            default: return osc::match(s.addr, a);
        }
    }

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

    void routeMessage(const std::string& addr, const std::vector<osc::Arg>& args, const std::string& types) {
        if (static_cast<int>(seen.size()) < kMaxSeen || seen.count(addr)) seen[addr] = types;
        std::vector<t_atom> vals(args.size());
        for (size_t i = 0; i < args.size(); ++i) argToAtom(args[i], vals[i]);
        const double now = oh::nowSeconds();
        bool hit = false;
        for (int i = 0; i < nslots; ++i) {
            Slot& s = slots[static_cast<size_t>(i)];
            if (!slotMatches(s, addr)) continue;
            hit = true;
            ++matched;
            s.types = types;
            s.last = oh::summary(args);
            s.last_time = now;
            ++s.count;
            if (vals.empty()) outletBang(i);
            else outletList(i, static_cast<int>(vals.size()), vals.data());

            std::vector<t_atom> full;
            full.reserve(vals.size() + 3);
            t_atom a;
            SETFLOAT(&a, static_cast<float>(i));
            full.push_back(a);
            SETSYMBOL(&a, gensym(addr.c_str()));
            full.push_back(a);
            SETSYMBOL(&a, gensym(types.c_str()));
            full.push_back(a);
            for (auto& v : vals) full.push_back(v);
            outletAnything(ctrlOutlet(), gensym("address"), static_cast<int>(full.size()), full.data());
        }
        if (!hit) {
            ++unmatched;
            outletBang(unmatchedOutlet());
        }
        repaint(gramsci::LAYER_MAIN);
    }

    int ctrlOutlet() const { return created; }
    int unmatchedOutlet() const { return created + 1; }

    // ------------------------------------------------------------------ messages
    void onBang(int) { bareData(); }
    void onFloat(int, float) { bareData(); }
    void onSymbol(int, t_symbol*) { bareData(); }
    void onList(int, int, t_atom*) { bareData(); }

    // values without an address: most likely outlet 0 of a gr.osc.receive
    void bareData() {
        if (!bare_warned)
            pd_error(&hdr.pd, "[%s] values without an address cannot be routed: connect outlet 1 (the middle one) "
                     "of [gr.osc.receive]", kObj);
        bare_warned = true;
        bare_time = oh::nowSeconds();
        repaint(gramsci::LAYER_MAIN);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "msg") { fromMsg(argc, argv); return; }
        if (!sel.empty() && sel[0] == '/') {                              // /addr values...
            std::vector<t_atom> a(1);
            SETSYMBOL(&a[0], s);
            a.insert(a.end(), argv, argv + argc);
            fromMsg(static_cast<int>(a.size()), a.data());
            return;
        }
        if (sel == "address" && argc >= 2 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol->s_name[0] == '/') {
            fromFull(argc, argv);
            return;
        }
        // the other answers of the control outlet of [gr.osc.receive]
        if (sel == "item" || sel == "count" || sel == "sent" || sel == "error" ||
            ((sel == "items" || sel == "state") && argc > 0)) return;
        if (!setParam(sel, argc, argv)) pd_error(&hdr.pd, "[%s] unknown message: %s", kObj, sel.c_str());
    }

    void fromMsg(int argc, t_atom* argv) {
        if (argc < 1 || argv[0].a_type != A_SYMBOL) {
            pd_error(&hdr.pd, "[%s] msg needs an address", kObj);
            return;
        }
        const std::string addr = argv[0].a_w.w_symbol->s_name;
        std::vector<osc::Arg> args;
        for (int i = 1; i < argc; ++i) {
            osc::Arg a;
            if (argv[i].a_type == A_SYMBOL) {
                a.type = osc::Type::String;
                a.text = argv[i].a_w.w_symbol->s_name;
            } else {
                a.type = osc::Type::Float;
                a.num = atom_getfloat(&argv[i]);
            }
            args.push_back(std::move(a));
        }
        routeMessage(addr, args, osc::typeTags({addr, args, 1}));
    }

    // The full message of gr.osc.receive outlet 1: address <addr> <types> <values...>
    void fromFull(int argc, t_atom* argv) {
        const oh::Message m = oh::messageFromAtoms(argc, argv);
        routeMessage(m.address, m.args, osc::typeTags(m));
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        if (sel == "port" || sel == "udp") {
            const int next = std::clamp(static_cast<int>(num(static_cast<float>(port))), 0, 65535);
            if (next != port || !port_obj) { port = next; openPort(port); }
        } else if (sel == "addr" || sel == "address") {
            if (argc < 2) return false;
            const int i = static_cast<int>(atom_getfloat(&argv[0]));
            if (i < 0 || i >= created) {
                pd_error(&hdr.pd, "[%s] slot %d does not exist (0..%d)", kObj, i, created - 1);
                return true;
            }
            slots[static_cast<size_t>(i)].addr = gramsci::atomsToText(argc - 1, argv + 1);
            if (i < nslots) oh::hub()->setSelected(slots[static_cast<size_t>(i)].addr);
        } else if (sel == "edit") {
            const int i = static_cast<int>(num(0.0f));
            if (i >= 0 && i < nslots) { closePicker(); edit_box.start(i, slots[static_cast<size_t>(i)].addr); }
        } else if (sel == "match") {
            if (argc < 2) return false;
            const int i = static_cast<int>(atom_getfloat(&argv[0]));
            if (i < 0 || i >= created) return true;
            slots[static_cast<size_t>(i)].mode =
                gramsci::choiceIndex(argc - 1, argv + 1, {"exact", "prefix", "osc"}, slots[static_cast<size_t>(i)].mode);
        } else if (sel == "slots") {
            int n = std::clamp(static_cast<int>(num(static_cast<float>(nslots))), kMinSlots, kMaxSlots);
            if (n > created) {
                pd_error(&hdr.pd, "[%s] created with %d slots; recreate the object for more", kObj, created);
                n = created;
            }
            nslots = n;
            edit_box.cancel();
            updateSize();
        } else if (sel == "follow") {
            follow = num(follow ? 1.0f : 0.0f) != 0.0f;
            last_sel_version = oh::hub()->selectionVersion() - 1;
        } else if (sel == "clear") {
            unmatched = matched = 0;
            for (auto& s : slots) {
                s.types.clear();
                s.last.clear();
                s.last_time = -10.0;
                s.count = 0;
            }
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

    void emitState() {
        t_atom a[4];
        SETFLOAT(&a[0], static_cast<float>(nslots));
        SETFLOAT(&a[1], static_cast<float>(port));
        SETFLOAT(&a[2], follow ? 1.0f : 0.0f);
        SETFLOAT(&a[3], static_cast<float>(unmatched));
        outletAnything(ctrlOutlet(), gensym("state"), 4, a);
        for (int i = 0; i < created; ++i) {
            t_atom b[3];
            SETFLOAT(&b[0], static_cast<float>(i));
            SETSYMBOL(&b[1], gensym(slots[static_cast<size_t>(i)].addr.c_str()));
            SETSYMBOL(&b[2], gensym(modeName(slots[static_cast<size_t>(i)].mode)));
            outletAnything(ctrlOutlet(), gensym("slot"), 3, b);
        }
        if (!listen_error.empty()) {
            t_atom c;
            SETSYMBOL(&c, gensym(listen_error.c_str()));
            outletAnything(ctrlOutlet(), gensym("error"), 1, &c);
        }
    }

    static const char* modeName(int m) {
        return m == 0 ? "exact" : (m == 1 ? "prefix" : "osc");
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("Routing");
        b.addInt("Slots", "slots", nslots, kMinSlots, created);
        b.addInt("Port (0 = inlet only)", "port", port, 0, 65535);
        b.addBool("Selected slot follows the hub", "follow", follow);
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
        w.msg("port", {static_cast<float>(port)});
        w.msg("slots", {static_cast<float>(nslots)});
        w.msg("follow", {follow ? 1.0f : 0.0f});
        for (int i = 0; i < created; ++i) {
            if (slots[static_cast<size_t>(i)].addr.empty()) continue;
            w.msg("addr", Atoms().f(static_cast<float>(i)).s(slots[static_cast<size_t>(i)].addr));
            w.msg("match", Atoms().f(static_cast<float>(i)).s(modeName(slots[static_cast<size_t>(i)].mode)));
        }
    }
    // the addresses and modes travel with the patch even though they are not property fields
    void saveState(StateWriter& w) {
        w.msg("slots", {static_cast<float>(nslots)});
        w.msg("follow", {follow ? 1.0f : 0.0f});
        for (int i = 0; i < created; ++i) {
            if (slots[static_cast<size_t>(i)].addr.empty()) continue;
            w.msg("addr", Atoms().f(static_cast<float>(i)).s(slots[static_cast<size_t>(i)].addr));
            w.msg("match", Atoms().f(static_cast<float>(i)).s(modeName(slots[static_cast<size_t>(i)].mode)));
        }
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s ? s : "", argc, argv); }
    void presetOutput() { emitState(); }

    // ------------------------------------------------------------------ picker
    int pickerRows() const {
        return std::max(1, static_cast<int>((static_cast<float>(height()) - kHeader - 8.0f) / kPickRow));
    }
    float pickerTop() const { return kHeader; }

    // the groups first (every level that has addresses below it, taken with match prefix), then the addresses
    void openPicker(int slot) {
        std::map<std::string, std::string> all = seen;
        for (const auto& e : oh::hub()->catalog()) all[e.address] = e.types;
        std::set<std::string> groups;
        for (const auto& kv : all)
            for (size_t p = kv.first.find('/', 1); p != std::string::npos; p = kv.first.find('/', p + 1))
                groups.insert(kv.first.substr(0, p + 1));
        choices.clear();
        for (const auto& g : groups) {
            int n = 0;
            for (const auto& kv : all) n += kv.first.rfind(g, 0) == 0 ? 1 : 0;
            if (n > 1) choices.push_back({g + "...", g, "all " + std::to_string(n), 1});
        }
        for (const auto& kv : all) choices.push_back({kv.first, kv.first, kv.second, 2});
        selected = slot;
        pick_scroll = 0;
        pick_hover = -1;
        picking = true;
        updateSize();
        repaint(gramsci::LAYER_ALL);
    }

    void closePicker() {
        if (!picking) return;
        picking = false;
        updateSize();
        repaint(gramsci::LAYER_ALL);
    }

    void choose(int idx) {
        if (idx < 0 || idx >= static_cast<int>(choices.size())) return;
        const int slot = selected >= 0 ? selected : 0;
        if (slot < created) {
            const Choice& c = choices[static_cast<size_t>(idx)];
            slots[static_cast<size_t>(slot)].addr = c.address;
            slots[static_cast<size_t>(slot)].mode = c.mode;
            beginEdit();
            oh::hub()->setSelected(c.address);
        }
        closePicker();
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, kHeader - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, kHeader, W - 1.0f, kHeader, 1.0f);
        }
        const float cy_h = kHeader * 0.5f;
        this->drawObjectName(g, kObj, 8.0f, cy_h, 8.5f, c_text, c_header);
        char buf[120];
        const double now = oh::nowSeconds();

        // header right: the port and how many slots
        g.setColor(port_obj || port == 0 ? c_dim : c_warn);
        if (port == 0) std::snprintf(buf, sizeof buf, "inlet");
        else std::snprintf(buf, sizeof buf, "udp %d", port);
        this->drawTextCY(g, buf, W - 166.0f, cy_h, 56.0f, 8.0f);
        g.setColor(c_dim);
        std::snprintf(buf, sizeof buf, "%d/%d", nslots, created);
        this->drawTextCY(g, buf, W - 100.0f, cy_h, 40.0f, 8.0f);
        g.setColor(c_text.withAlpha(0.75f));
        const float cd = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy_h + cd, W - 11.0f, cy_h - cd, 1.4f);
        g.drawLine(W - 11.0f, cy_h - cd, W - 8.0f, cy_h + cd, 1.4f);
        if (!expanded) return;

        if (now - bare_time < 3.0) {
            g.setColor(c_warn);
            this->drawTextCY(g, "no address: use outlet 1", 100.0f, cy_h, std::max(10.0f, W - 270.0f), 7.0f);
        }

        // one row per slot
        for (int i = 0; i < nslots; ++i) {
            const Slot& s = slots[static_cast<size_t>(i)];
            const float y = kHeader + i * kRowH;
            if (i == selected) {
                g.setColor(c_accent.withAlpha(0.16f));
                g.fillRect(4.0f, y, W - 8.0f, kRowH);
            }
            g.setColor(c_dim);
            std::snprintf(buf, sizeof buf, "%d", i);
            this->drawTextCY(g, buf, 8.0f, y + kRowH * 0.5f, 12.0f, 7.0f);
            const float aw = std::max(20.0f, W - kArrowX - 26.0f);
            const bool typing = edit_box.row() == i;
            g.setColor(c_field);
            g.fillRoundedRect(19.0f, y + 1.5f, aw + 4.0f, kRowH - 3.0f, 3.0f);
            if (typing) {
                g.setColor(c_accent);
                g.strokeRoundedRect(19.5f, y + 2.0f, aw + 3.0f, kRowH - 4.0f, 3.0f, 1.0f);
            }
            g.setColor(s.addr.empty() && !typing ? c_dim : c_text);
            this->drawTextCY(g, typing ? edit_box.text() : s.addr.empty() ? "click to type" : s.addr, 22.0f,
                             y + kRowH * 0.5f, aw, 8.0f);
            g.setColor(c_dim);
            g.drawLucideIcon("chevron-down", W - kArrowX, y + (kRowH - 11.0f) * 0.5f, 11.0f, 1.4f);
            g.setColor(c_btn);
            g.fillRoundedRect(W - kModeX - 3.0f, y + 2.0f, 34.0f, kRowH - 4.0f, 3.0f);
            g.setColor(c_text);
            std::snprintf(buf, sizeof buf, "%s", modeName(s.mode));
            this->drawTextCY(g, buf, W - kModeX, y + kRowH * 0.5f, 30.0f, 7.0f);
            g.setColor(c_dim);
            this->drawTextCY(g, s.types.empty() ? "-" : s.types, W - 150.0f, y + kRowH * 0.5f, 40.0f, 7.0f);
            g.setColor(c_text);
            this->drawTextCY(g, s.last.empty() ? "" : s.last, W - 108.0f, y + kRowH * 0.5f, 86.0f, 7.0f);
            g.setColor(now - s.last_time < 0.5 ? c_led : c_border);
            g.fillEllipse(W - 15.0f, y + kRowH * 0.5f - 3.0f, 6.0f, 6.0f);
        }

        if (picking) drawPicker(g, W);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    void drawPicker(gramsci::Graphics& g, float W) {
        const float top = pickerTop(), rowH = kPickRow;
        const int rows = pickerRows();
        const float w = W - 12.0f, x = 6.0f, h = rowH * rows + 6.0f;
        g.setColor(c_btn);
        g.fillRoundedRect(x, top, w, h, 4.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(x, top, w, h, 4.0f, 1.0f);
        if (choices.empty()) {
            g.setColor(c_dim);
            this->drawTextCY(g, "no addresses seen yet", x + 8.0f, top + 14.0f, w - 16.0f, 8.0f);
            return;
        }
        for (int i = 0; i < rows; ++i) {
            const int idx = pick_scroll + i;
            if (idx >= static_cast<int>(choices.size())) break;
            const float ry = top + 3.0f + i * rowH;
            if (idx == pick_hover) {
                g.setColor(c_accent.withAlpha(0.25f));
                g.fillRect(x + 2.0f, ry, w - 4.0f, rowH);
            }
            const Choice& e = choices[static_cast<size_t>(idx)];
            g.setColor(e.mode == 1 ? c_accent : c_text);
            this->drawTextCY(g, e.label, x + 6.0f, ry + rowH * 0.5f, w * 0.55f, 8.0f);
            g.setColor(c_dim);
            this->drawTextCY(g, e.types, x + 6.0f + w * 0.57f, ry + rowH * 0.5f, w * 0.40f, 8.0f);
        }
        if (pick_scroll > 0) {
            g.setColor(c_accent);
            this->drawTextCY(g, "^", x + w - 14.0f, top + 8.0f, 10.0f, 8.0f);
        }
        if (pick_scroll + rows < static_cast<int>(choices.size())) {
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
            if (y >= top && y < top + kPickRow * rows + 6.0f) {
                if (x > W - 26.0f) {                       // a page up or down
                    const int page = std::max(1, rows - 1);
                    const int last = std::max(0, static_cast<int>(choices.size()) - rows);
                    pick_scroll = y < top + kPickRow * rows * 0.5f ? std::max(0, pick_scroll - page)
                                                                   : std::min(last, pick_scroll + page);
                    repaint(gramsci::LAYER_ALL);
                    return;
                }
                choose(pick_scroll + static_cast<int>((y - top - 3.0f) / kPickRow));
                return;
            }
            closePicker();
            return;
        }
        const int i = y < kHeader ? -1 : static_cast<int>((y - kHeader) / kRowH);
        const bool on_address = i >= 0 && i < nslots && x >= 19.0f && x < W - kArrowX - 3.0f;
        if (edit_box.row() >= 0) {
            const bool same = on_address && edit_box.row() == i;
            if (!same) edit_box.confirm();
            if (same) return;
        }
        if (y < kHeader) {
            if (!expanded || x >= W - 20.0f) {
                expanded = !expanded;
                updateSize();
                repaint(gramsci::LAYER_ALL);
                return;
            }
            if (x > W - 166.0f && x < W - 110.0f) {
                dragging_port = true;
                drag_y = y;
                drag_port = port;
            }
            return;
        }
        if (!expanded) return;
        if (i < 0 || i >= nslots) return;
        selected = i;
        Slot& s = slots[static_cast<size_t>(i)];
        if (on_address) {
            edit_box.start(i, s.addr);
        } else if (x >= W - kArrowX - 3.0f && x < W - kModeX - 3.0f) {
            openPicker(i);
        } else if (x >= W - kModeX - 3.0f && x < W - kModeX + 31.0f) {
            s.mode = (s.mode + 1) % 3;
            beginEdit();
        }
        repaint(gramsci::LAYER_ALL);
    }

    void mouseDragged(float, float y, float, float, int) {
        if (!dragging_port) return;
        const int next = std::clamp(drag_port + static_cast<int>(std::lround((drag_y - y) * 0.5f)), 0, 65535);
        if (next != port) { port = next; repaint(gramsci::LAYER_ALL); }
    }
    void mouseReleased(float, float, int) {
        if (!dragging_port) return;
        dragging_port = false;
        openPort(port);
        repaint(gramsci::LAYER_ALL);
    }

    void mouseMoved(float x, float y, int) {
        if (!picking) return;
        const float top = pickerTop();
        int h = -1;
        if (y >= top + 3.0f && y < top + 3.0f + kPickRow * pickerRows()) {
            const int idx = pick_scroll + static_cast<int>((y - top - 3.0f) / kPickRow);
            if (idx >= 0 && idx < static_cast<int>(choices.size()) && x < static_cast<float>(width()) - 26.0f) h = idx;
        }
        if (h != pick_hover) { pick_hover = h; repaint(gramsci::LAYER_MAIN); }
    }
};

extern "C" void setup_gr0x2eosc0x2eroute(void) {
    GrOscRoute::registerClass("gr.osc.route", false, CLASS_DEFAULT);
}
extern "C" void setup_gr0x2eosc0x2eroute0x7e(void) { setup_gr0x2eosc0x2eroute(); }
