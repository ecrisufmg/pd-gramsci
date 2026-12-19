/**
 * @file osc_control.cpp
 * @brief gr.osc.control - control and observe the gr.* interface objects of a patch over Open Sound Control.
 *
 * [gr.osc.control @prefix /gr/<patch> @rate 30 @on 1]
 *
 * The object opens no socket: the transport is wired to it ([gr.osc.receive] outlet 1 -> control ->
 * [gr.osc.send], or [gr.net.server]). It takes every known gr.* object of its canvas and of what is inside it.
 *
 * Inlet: address <address> <types> <values...>, or a message whose selector is the address; on [0|1], sync,
 *   list, scan, dump, prefix <p>, rate <ms>.
 * Outlet: send <address> <values...>
 *
 * Addresses: <prefix>/[<subpatch>/...]<key>[/<index>], with <prefix>/list and <prefix>/sync (also /gr/list and
 * /gr/sync) as requests. The objects are not changed: every <rate> ms their state is asked for with the
 * `gr-preset` message of [gr.preset] and only what changed is sent. Only the main value of the classes in
 * kSpecs can be written from outside; nothing else received is ever passed on to an object.
 */

#include "gramsci.hpp"
#include "gr_oscui.h"
#include "gr_scope.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace scope = gramsci::scope;

class GrOscControl : public gramsci::Object<GrOscControl> {
public:
    using Color = gramsci::Color;
    using Message = std::vector<t_atom>;

    static constexpr const char* kObj = "gr.osc.control";
    static constexpr float kWidth = 230.0f, kHeight = 40.0f;
    static constexpr int kReplyInlet = 50;
    static constexpr float kDefaultRate = 30.0f, kMinRate = 5.0f, kMaxRate = 10000.0f;
    static constexpr double kLedMs = 150.0;

    enum class Kind { Scalar, Pair, Step, Toggle, Bars, Faders };

    // The classes that take part: the message of their state that carries the value (the only one written), and
    // the properties that hold their background, text and accent colors (null: the colors of the theme)
    struct Spec {
        const char* cls;
        const char* selector;
        Kind kind;
        const char *bg, *fg, *accent;
    };
    static constexpr Spec kSpecs[] = {
        {"gr.slider", "set", Kind::Scalar, "bgcolor", nullptr, "color"},
        {"gr.rslider", "values", Kind::Pair, "bgcolor", nullptr, "color"},
        {"gr.knob", "set", Kind::Scalar, nullptr, "set_textcolor", "set_accent"},
        {"gr.numbox", "set", Kind::Scalar, "bgcolor", "color", "activecolor"},
        {"gr.toggle", "set", Kind::Step, "bg", "labelcolor", "accent"},
        {"gr.button", "set", Kind::Toggle, "bg", "fg", "accent"},
        {"gr.radio", "set", Kind::Step, nullptr, nullptr, nullptr},
        {"gr.tab", "setindex", Kind::Step, "bg", "fg", "accent"},
        {"gr.ddmenu", "set", Kind::Step, "bgcolor", "textcolor", "accent"},
        {"gr.multislider", "values", Kind::Bars, "set_bgcolor", "set_textcolor", "set_barcolor"},
        {"gr.gain~", "set", Kind::Faders, "bgcolor", nullptr, "color"},
    };

    // One object of the patch, as seen by one snapshot()
    struct Item {
        scope::Found found;                 // the pointer is only good until an outlet is used
        const Spec* spec = nullptr;
        std::string address;                // without the prefix: "/synth/slider-0"
        std::string key;                    // as held by the object
        bool automatic = false;
        std::vector<float> values;
        std::vector<t_atom> items;          // choices, for the classes that state them
    };

    // settings
    bool on = true;
    std::string prefix_;                    // empty: /gr/<patch>
    std::string prefix_args_;
    float rate_ms = kDefaultRate;

    // what was last known by the other side, by address without the prefix
    std::map<std::string, std::vector<float>> last_;
    std::set<std::string> warned_;
    std::string shown_prefix_;              // the prefix in use, for the box
    int count_ = -1;

    // replies of the objects
    std::string reply_name_;
    std::vector<Message> data_, info_;
    std::string reply_key_;
    bool reply_automatic_ = false;

    // interface
    bool dark = true;
    gramsci::theme::Theme colors_;
    double in_time_ = -1.0, out_time_ = -1.0;
    bool in_lit_ = false, out_lit_ = false;
    t_clock* clock_ = nullptr;
    double created_ = 0.0;

    // cleared when the object is freed, which what follows an outlet may do
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

    // the controllers of every patch, in order of creation: they must not share a prefix
    struct Registry {
        std::mutex mutex;
        std::vector<GrOscControl*> all;
    };
    static Registry& registry() {
        static Registry r;
        return r;
    }
    t_symbol* instance_ = nullptr;          // differs between instances of Pd in one process

    ~GrOscControl() {
        stopRenderWorker();
        *alive_ = false;
        if (clock_) clock_free(clock_);
        std::lock_guard<std::mutex> lock(registry().mutex);
        auto& all = registry().all;
        all.erase(std::remove(all.begin(), all.end(), this), all.end());
    }

    // ------------------------------------------------------------------ setup
    void onTheme(const gramsci::theme::Theme& t) {
        colors_ = t;
        dark = t.dark();
    }

    void applyOwnPalette(bool isDark) {
        dark = isDark;
        if (const gramsci::theme::Theme* t = gramsci::theme::builtin(isDark ? "dark" : "light")) onTheme(*t);
    }

    void setup(const gramsci::ArgParser& p) {
        prefix_ = prefix_args_ = p.getText("prefix", p.getPositionalString(0, ""));
        rate_ms = std::clamp(p.getFloat("rate", kDefaultRate), kMinRate, kMaxRate);
        on = p.getBool("on", true);
        applyOwnPalette(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);

        createInlets(1);
        createOutlets(1);
        setSize(std::max(120.0f, p.getFloat("width w", kWidth)), kHeight);
        setResizable(true, 120, static_cast<int>(kHeight), false);

        char name[64];
        std::snprintf(name, sizeof name, "gr-osc-control-%p", static_cast<void*>(this));
        reply_name_ = name;
        bindExtra(reply_name_.c_str(), kReplyInlet);

        instance_ = gensym("gr-osc-control");
        {
            std::lock_guard<std::mutex> lock(registry().mutex);
            registry().all.push_back(this);
        }
        clock_ = clock_new(this, reinterpret_cast<t_method>(&GrOscControl::onTick));
        // the first look comes after the whole patch has been loaded
        created_ = clock_getlogicaltime();
        clock_delay(clock_, on ? rate_ms : 0.0);
    }

    void onResized(int w, int) { setSize(static_cast<float>(w), kHeight); }

    // ------------------------------------------------------------------ prefix
    std::string basePrefix() {
        std::string text = prefix_;
        if (text.empty()) text = "/gr/" + scope::canvasName(scope::fileCanvas(hdr.canvas));
        std::string out, part;
        text += '/';
        for (const char c : text) {
            if (c != '/') { part += c; continue; }
            if (!part.empty()) out += "/" + scope::addressPart(part);
            part.clear();
        }
        return out;
    }

    // the base prefix, numbered when an earlier controller already uses it
    std::string prefix() {
        std::set<std::string> taken;
        std::string mine, base;
        {
            std::lock_guard<std::mutex> lock(registry().mutex);
            for (GrOscControl* c : registry().all) {
                if (c->instance_ != instance_) continue;
                const std::string b = c->basePrefix();
                std::string candidate = b;
                for (int n = 1; taken.count(candidate); ++n) candidate = b + "-" + std::to_string(n);
                taken.insert(candidate);
                if (c == this) { mine = candidate; base = b; break; }
            }
        }
        if (mine != shown_prefix_) {
            gramsci::StateLock lk(stateMutex());
            shown_prefix_ = mine;
            if (mine != base)
                post("[%s] the prefix %s is already in use: this one uses %s", kObj, base.c_str(), mine.c_str());
            repaint(gramsci::LAYER_ALL);
        }
        return mine;
    }

    // ------------------------------------------------------------------ what the objects say
    static const Spec* specOf(const char* cls) {
        for (const Spec& s : kSpecs)
            if (std::strcmp(s.cls, cls) == 0) return &s;
        return nullptr;
    }

    void onInlet(int id, t_symbol* s, int argc, t_atom* argv) {
        if (id != kReplyInlet || !s) return;
        if (s == gensym("data")) data_.emplace_back(argv, argv + argc);
        else if (s == gensym("info")) info_.emplace_back(argv, argv + argc);
        else if (s == gensym("key") && argc >= 2) {
            reply_key_ = atom_getsymbol(argv)->s_name;
            reply_automatic_ = atom_getfloat(argv + 1) != 0.0f;
        }
    }

    static std::string word(const t_atom& a) {
        if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
        char b[32];
        std::snprintf(b, sizeof b, "%g", static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a))));
        return b;
    }

    // the value of the object, as numbers, and its choices; no user code runs
    void readState(t_gobj* object, const Spec& spec, std::vector<float>& values, std::vector<t_atom>* items) {
        data_.clear();
        scope::call(object, "get", gensym(reply_name_.c_str()));
        values.clear();
        if (items) items->clear();
        for (const Message& m : data_) {
            if (m.empty() || m[0].a_type != A_SYMBOL) continue;
            const char* sel = m[0].a_w.w_symbol->s_name;
            if (items && std::strcmp(sel, "items") == 0) items->assign(m.begin() + 1, m.end());
            if (std::strcmp(sel, spec.selector) != 0 || m.size() < 2) continue;
            if (spec.kind == Kind::Faders && m.size() >= 3) {       // set <fader> <value>
                const int i = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&m[1])));
                if (i < 0 || i > 1023) continue;
                if (static_cast<size_t>(i) >= values.size()) values.resize(static_cast<size_t>(i) + 1, 0.0f);
                values[static_cast<size_t>(i)] = atom_getfloat(const_cast<t_atom*>(&m[2]));
            } else {
                for (size_t i = 1; i < m.size(); ++i) values.push_back(atom_getfloat(const_cast<t_atom*>(&m[i])));
            }
        }
        data_.clear();
    }

    void queryKey(Item& it) {
        reply_key_.clear();
        reply_automatic_ = false;
        scope::call(it.found.object, "key", gensym(reply_name_.c_str()));
        it.key = reply_key_;
        it.automatic = reply_automatic_ && !reply_key_.empty();
    }

    std::vector<Message> describe(t_gobj* object) {
        info_.clear();
        scope::call(object, "describe", gensym(reply_name_.c_str()));
        std::vector<Message> out;
        out.swap(info_);
        return out;
    }

    // ------------------------------------------------------------------ the objects and their addresses
    static std::string shortClass(const std::string& cls) {
        return cls.compare(0, 3, "gr.") == 0 ? cls.substr(3) : cls;
    }

    void warnOnce(const std::string& address, const std::string& used) {
        if (warned_.insert(address + " " + used).second)
            post("[%s] two objects at %s: one of them answers at %s", kObj, address.c_str(), used.c_str());
    }

    // Scans the canvas and gives every object its address. Objects without a key receive one in the format of
    // [gr.preset] ("gr.slider-0"), saved with the patch; inside an abstraction, whose instances share a file,
    // the position in the canvas stands for it.
    std::vector<Item> snapshot() {
        std::vector<Item> out;
        if (!hdr.canvas) return out;
        const auto found = scope::scan(hdr.canvas, [](const char* cls) { return specOf(cls) != nullptr; });
        for (const auto& f : found) {
            Item it;
            it.found = f;
            it.spec = specOf(f.cls.c_str());
            readState(f.object, *it.spec, it.values, &it.items);
            if (it.values.empty()) continue;            // nothing to show (a momentary button)
            queryKey(it);
            out.push_back(std::move(it));
        }

        auto keyPart = [](const Item& it) {
            const std::string k = it.automatic ? shortClass(it.key) : it.key;
            return scope::addressPart(k);
        };
        std::set<std::string> taken = {"/list", "/sync"};
        for (const bool automatic : {false, true})      // names given by the user come first
            for (auto& it : out) {
                if (it.key.empty() || it.automatic != automatic) continue;
                const std::string address = "/" + it.found.path + keyPart(it);
                if (taken.insert(address).second) it.address = address;
            }
        for (auto& it : out) {
            if (!it.address.empty()) continue;
            const std::string base = "/" + it.found.path;
            const bool named = !it.key.empty() && !it.automatic;
            const std::string wanted = it.key.empty() ? std::string() : base + keyPart(it);
            if (named || (!it.found.keyable && !it.key.empty())) {
                std::string address;
                for (int n = 1;; ++n) {
                    address = wanted + "-" + std::to_string(n);
                    if (!taken.count(address)) break;
                }
                taken.insert(address);
                it.address = address;
                warnOnce(wanted, address);
                continue;
            }
            const std::string cls = shortClass(it.found.cls);
            int n = it.found.keyable ? 0 : it.found.ordinal;
            while (taken.count(base + cls + "-" + std::to_string(n))) ++n;
            it.address = base + cls + "-" + std::to_string(n);
            taken.insert(it.address);
            if (it.found.keyable && canAssignKeys()) {
                const std::string key = it.found.cls + "-" + std::to_string(n);
                scope::call(it.found.object, "assign", gensym(key.c_str()));
                if (!wanted.empty()) warnOnce(wanted, it.address);      // a copy of an object
            }
        }
        setCount(static_cast<int>(out.size()));
        return out;
    }

    // Storing a key marks the patch as modified, and Pd reports that to the patch window: while a
    // patch is being opened the window does not exist yet, so keys wait until it is on screen. A patch
    // that stays hidden (no GUI) gets them after a short delay.
    bool canAssignKeys() {
        t_canvas* c = canvas();
        while (c && c->gl_owner) c = c->gl_owner;
        return (c && glist_isvisible(c)) || clock_gettimesince(created_) > 3000.0;
    }

    void setCount(int n) {
        if (n == count_) return;
        gramsci::StateLock lk(stateMutex());
        count_ = n;
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ output
    static t_atom symbolAtom(const std::string& s) {
        t_atom a;
        SETSYMBOL(&a, gensym(s.c_str()));
        return a;
    }
    static t_atom floatAtom(float f) {
        t_atom a;
        SETFLOAT(&a, f);
        return a;
    }
    static Message numbers(const std::vector<float>& values) {
        Message m;
        for (const float v : values) m.push_back(floatAtom(v));
        return m;
    }

    struct Outgoing {
        std::string address;
        Message args;
    };

    // Sends the messages in order. Returns false if the object was deleted by what one of them did.
    bool sendAll(const std::vector<Outgoing>& out) {
        const std::shared_ptr<bool> alive = alive_;
        for (const Outgoing& m : out) {
            Message a;
            a.reserve(m.args.size() + 1);
            a.push_back(symbolAtom(m.address));
            a.insert(a.end(), m.args.begin(), m.args.end());
            out_time_ = clock_getlogicaltime();
            outletAnything(0, gensym("send"), static_cast<int>(a.size()), a.data());
            if (!*alive) return false;
        }
        return true;
    }

    static bool same(float a, float b) {
        return a == b || std::fabs(a - b) <= 1e-6f * std::max(1.0f, std::fabs(a)) || (std::isnan(a) && std::isnan(b));
    }
    static bool same(const std::vector<float>& a, const std::vector<float>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (!same(a[i], b[i])) return false;
        return true;
    }

    static void onTick(GrOscControl* self) { self->tick(); }

    void tick() {
        const std::string pre = prefix();       // also what the box shows
        if (!on) {
            updateLeds();
            return;
        }
        clock_delay(clock_, rate_ms);
        std::map<std::string, std::vector<float>> now;
        std::vector<Outgoing> changed;
        for (const Item& it : snapshot()) {
            const auto old = last_.find(it.address);
            if (old != last_.end() && !same(old->second, it.values))
                changed.push_back({pre + it.address, numbers(it.values)});
            now[it.address] = it.values;
        }
        last_.swap(now);
        if (!sendAll(changed)) return;
        updateLeds();
    }

    void sync() {
        if (!on) return;
        const std::string pre = prefix();
        std::vector<Outgoing> out;
        last_.clear();
        for (const Item& it : snapshot()) {
            out.push_back({pre + it.address, numbers(it.values)});
            last_[it.address] = it.values;
        }
        sendAll(out);
    }

    // ------------------------------------------------------------------ list
    static std::vector<std::string> words(const std::string& text) {
        std::vector<std::string> out;
        std::string w;
        for (const char c : text + " ") {
            if (c != ' ') w += c;
            else if (!w.empty()) { out.push_back(w); w.clear(); }
        }
        return out;
    }

    void addProps(const Item& it, const std::vector<Message>& info, const std::string& address,
                  const std::string& listPrefix, std::vector<Outgoing>& out) const {
        std::map<std::string, t_atom> fields;
        Message theme;
        for (const Message& m : info) {
            if (m.empty() || m[0].a_type != A_SYMBOL) continue;
            const std::string what = m[0].a_w.w_symbol->s_name;
            if (what == "colors" && m.size() >= 4) theme.assign(m.begin() + 1, m.end());
            else if (what == "prop" && m.size() >= 4) fields[word(m[1])] = m[3];
        }
        auto prop = [&](const char* name, const Message& values) {
            Message a = {symbolAtom(address), symbolAtom(name)};
            a.insert(a.end(), values.begin(), values.end());
            out.push_back({listPrefix + "/prop", a});
        };
        auto field = [&](const char* name) -> const t_atom* {
            const auto f = fields.find(name);
            return f == fields.end() ? nullptr : &f->second;
        };
        auto pass = [&](const char* name, const char* from, const char* other = nullptr) {
            const t_atom* a = field(from);
            if (!a && other) a = field(other);
            if (a && !(a->a_type == A_SYMBOL && !*a->a_w.w_symbol->s_name)) prop(name, {*a});
        };
        const std::string cls = it.found.cls;
        const Kind kind = it.spec->kind;

        if (kind == Kind::Toggle) {
            prop("min", {floatAtom(0)});
            prop("max", {floatAtom(1)});
        } else if (cls == "gr.toggle") {
            const t_atom* n = field("states");
            prop("min", {floatAtom(0)});
            prop("max", {floatAtom(n ? atom_getfloat(const_cast<t_atom*>(n)) - 1.0f : 1.0f)});
            pass("states", "states");
        } else {
            pass("min", "min", "set_min");
            pass("max", "max", "set_max");
            pass("mode", "mode", "set_mode");
        }
        if (const t_atom* v = field("vert"))
            prop("orientation", {symbolAtom(atom_getfloat(const_cast<t_atom*>(v)) != 0.0f ? "vertical" : "horizontal")});
        else if (const t_atom* h = field("set_horizontal"))
            prop("orientation", {symbolAtom(atom_getfloat(const_cast<t_atom*>(h)) != 0.0f ? "horizontal" : "vertical")});

        // the choices: from the state (radio, ddmenu), else from the text of the properties (tab)
        Message choices = it.items;
        if (cls == "gr.tab")
            if (const t_atom* t = field("items"))
                for (std::string w : words(word(*t))) {
                    if (w.compare(0, 7, "lucide:") == 0) {      // lucide:icon[:text]
                        const size_t colon = w.find(':', 7);
                        w = colon == std::string::npos ? w.substr(7) : w.substr(colon + 1);
                    }
                    choices.push_back(symbolAtom(w));
                }
        if (!choices.empty()) prop("items", choices);
        if (kind == Kind::Bars || kind == Kind::Faders)
            prop("count", {floatAtom(static_cast<float>(it.values.size()))});

        pass("label", "label", "set_label");
        pass("unit", "set_unit");
        if (cls == "gr.button") pass("text", "text");
        pass("bipolar", "set_bipolar");

        // colors: the object's own where it has them, else the theme's
        const char* const names[3] = {"bg", "fg", "accent"};
        const char* const own[3] = {it.spec->bg, it.spec->fg, it.spec->accent};
        for (int i = 0; i < 3; ++i) {
            const t_atom* a = own[i] ? field(own[i]) : nullptr;
            if (a) prop(names[i], {*a});
            else if (theme.size() >= 3) prop(names[i], {theme[static_cast<size_t>(i)]});
        }
        if (!it.found.path.empty())
            prop("canvas", {symbolAtom(it.found.path.substr(0, it.found.path.size() - 1))});
    }

    void sendList() {
        if (!on) return;
        const std::string pre = prefix(), list = pre + "/list";
        const std::vector<Item> items = snapshot();
        std::vector<Outgoing> out;
        out.push_back({list + "/begin", {floatAtom(static_cast<float>(items.size()))}});
        for (const Item& it : items) {
            const std::vector<Message> info = describe(it.found.object);
            float box[4] = {0, 0, 0, 0};
            std::string label = "-";
            for (const Message& m : info) {
                if (m.empty() || m[0].a_type != A_SYMBOL) continue;
                const std::string what = m[0].a_w.w_symbol->s_name;
                if (what == "box" && m.size() >= 5)
                    for (int i = 0; i < 4; ++i)
                        box[i] = atom_getfloat(const_cast<t_atom*>(&m[static_cast<size_t>(i) + 1]));
                else if (what == "caption" && m.size() >= 2) label = word(m[1]);
            }
            const std::string address = pre + it.address;
            out.push_back({list + "/item",
                           {symbolAtom(address), symbolAtom(shortClass(it.found.cls)),
                            floatAtom(box[0] + static_cast<float>(it.found.dx)),
                            floatAtom(box[1] + static_cast<float>(it.found.dy)), floatAtom(box[2]),
                            floatAtom(box[3]), symbolAtom(label)}});
            addProps(it, info, address, list, out);
        }
        out.push_back({list + "/end", {}});
        last_.clear();
        for (const Item& it : items) {
            out.push_back({pre + it.address, numbers(it.values)});
            last_[it.address] = it.values;
        }
        sendAll(out);
    }

    // ------------------------------------------------------------------ input
    // <address> <values...> from the network
    void receive(const std::string& address, int argc, t_atom* argv) {
        if (!on) return;
        const std::string pre = prefix();
        in_time_ = clock_getlogicaltime();
        if (address == "/gr/list" || address == pre + "/list") { sendList(); return; }
        if (address == "/gr/sync" || address == pre + "/sync") { sync(); return; }
        if (address.size() <= pre.size() + 1 || address.compare(0, pre.size(), pre) != 0 || address[pre.size()] != '/')
            return;

        // only finite numbers are ever written
        std::vector<float> in;
        for (int i = 0; i < argc; ++i) {
            if (argv[i].a_type != A_FLOAT || !std::isfinite(atom_getfloat(&argv[i]))) return;
            in.push_back(atom_getfloat(&argv[i]));
        }
        if (in.empty()) return;

        const std::string rel = address.substr(pre.size());
        const std::vector<Item> items = snapshot();
        const Item* target = nullptr;
        int index = -1;
        for (const Item& it : items)
            if (it.address == rel) target = &it;
        if (!target) {          // <object>/<index>: one element of a list
            const size_t slash = rel.rfind('/');
            const std::string tail = rel.substr(slash + 1);
            if (tail.empty() || tail.size() > 6 || tail.find_first_not_of("0123456789") != std::string::npos) return;
            for (const Item& it : items)
                if (it.address == rel.substr(0, slash)) target = &it;
            index = std::stoi(tail);
        }
        if (target) apply(*target, index, in);
    }

    // Writes a value into an object and lets it send it out, without sending it back to the network. Sends
    // it back only if the object holds something else (a limit, a choice that does not exist).
    void apply(const Item& it, int index, const std::vector<float>& in) {
        const Kind kind = it.spec->kind;
        std::vector<float> want = it.values;
        const int n = static_cast<int>(want.size());
        const bool list = kind == Kind::Pair || kind == Kind::Bars || kind == Kind::Faders;
        if (index >= 0) {
            if (!list || index >= n) return;
            want[static_cast<size_t>(index)] = in[0];
        } else if (kind == Kind::Scalar) {
            want[0] = in[0];
        } else if (kind == Kind::Step) {
            want[0] = std::round(std::clamp(in[0], -1.0e6f, 1.0e6f));
        } else if (kind == Kind::Toggle) {
            want[0] = in[0] != 0.0f ? 1.0f : 0.0f;
        } else if (kind == Kind::Pair) {
            if (in.size() < 2) return;
            want = {in[0], in[1]};
        } else if (in.size() == 1) {                    // one value for every bar or fader
            std::fill(want.begin(), want.end(), in[0]);
        } else {
            std::copy_n(in.begin(), std::min(in.size(), want.size()), want.begin());
        }

        // [gr.multislider] takes its values as they come: keep them inside its range
        std::vector<float> send = want;
        if (kind == Kind::Bars) {
            float lo = -HUGE_VALF, hi = HUGE_VALF;
            for (const Message& m : describe(it.found.object)) {
                if (m.size() < 4 || word(m[0]) != "prop") continue;
                if (word(m[1]) == "set_min") lo = atom_getfloat(const_cast<t_atom*>(&m[3]));
                if (word(m[1]) == "set_max") hi = atom_getfloat(const_cast<t_atom*>(&m[3]));
            }
            if (lo > hi) std::swap(lo, hi);
            for (float& v : send) v = std::clamp(v, lo, hi);
        }

        // no user code runs before `output`
        t_gobj* object = it.found.object;
        scope::call(object, "begin");
        auto set = [&](const Message& values) {
            Message a = {symbolAtom(it.spec->selector)};
            a.insert(a.end(), values.begin(), values.end());
            scope::call(object, "set", a.data(), static_cast<int>(a.size()));
        };
        if (kind == Kind::Faders && n > 1) {
            for (int i = 0; i < n; ++i)
                set({floatAtom(static_cast<float>(i)), floatAtom(send[static_cast<size_t>(i)])});
        } else {
            set(numbers(send));
        }
        scope::call(object, "end");

        std::vector<float> got;
        readState(object, *it.spec, got, nullptr);
        const bool exact = same(got, want);
        last_[it.address] = exact ? got : want;         // a difference is sent at the next look
        if (exact || !same(got, it.values)) scope::call(object, "output");   // nothing of `it` after this
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { sync(); }
    void onFloat(int, float) {}
    void onList(int, int argc, t_atom* argv) {
        if (argc == 0) sendList();                      // [list(
        else if (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol->s_name[0] == '/')
            receive(argv[0].a_w.w_symbol->s_name, argc - 1, argv + 1);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (!sel.empty() && sel[0] == '/') receive(sel, argc, argv);
        else if (sel == "address") {                    // address <address> <types> <values...>
            if (argc >= 2 && argv[0].a_type == A_SYMBOL)
                receive(argv[0].a_w.w_symbol->s_name, argc - 2, argv + 2);
        } else if (sel == "sync") sync();
        else if (sel == "list") sendList();
        else if (sel == "scan") snapshot();
        else if (sel == "dump") dump();
        else if (!setParam(sel, argc, argv)) pd_error(&hdr.pd, "[%s] unknown message: %s", kObj, sel.c_str());
    }

    void dump() {
        const std::string pre = prefix();
        const std::vector<Item> items = snapshot();
        post("[%s] %s: %d objects%s", kObj, pre.c_str(), static_cast<int>(items.size()), on ? "" : " (off)");
        for (const Item& it : items) {
            std::string values;
            for (size_t i = 0; i < it.values.size() && i < 16; ++i) values += " " + word(floatAtom(it.values[i]));
            if (it.values.size() > 16) values += " ...";
            post("  %s%s (%s)%s", pre.c_str(), it.address.c_str(), it.found.cls.c_str(), values.c_str());
        }
    }

    void setOn(bool want) {
        if (want == on) return;
        on = want;
        last_.clear();              // switching on again starts from what is there, without sending it
        in_time_ = out_time_ = -1.0;
        in_lit_ = out_lit_ = false;
        clock_delay(clock_, 0.0);
        repaint(gramsci::LAYER_ALL);
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        if (sel == "on") setOn(num(1.0f) != 0.0f);
        else if (sel == "prefix") {
            const std::string next = gramsci::atomsToText(argc, argv);
            if (next != prefix_) {
                prefix_ = next;
                prefix();
            }
        } else if (sel == "rate") {
            rate_ms = std::clamp(num(rate_ms), kMinRate, kMaxRate);
            if (on) clock_delay(clock_, rate_ms);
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
        b.section("OSC");
        b.addBool("Active", "on", on);
        b.addText("Prefix (empty: /gr/patch)", "prefix", prefix_.c_str());
        b.addFloat("Interval between looks (ms)", "rate", rate_ms, kMinRate, kMaxRate);
        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }

    // A prefix typed in the box stays there ($0 keeps working): only a changed one is saved apart
    bool savesProperty(const std::string& name) const {
        return name != "prefix" || restoringState() || prefix_ != prefix_args_;
    }

    // ------------------------------------------------------------------ interface
    void updateLeds() {
        const bool in = in_time_ >= 0.0 && clock_gettimesince(in_time_) < kLedMs;
        const bool out = out_time_ >= 0.0 && clock_gettimesince(out_time_) < kLedMs;
        if (in == in_lit_ && out == out_lit_) return;
        gramsci::StateLock lk(stateMutex());
        in_lit_ = in;
        out_lit_ = out;
        repaint(gramsci::LAYER_MAIN);
    }

    void draw(gramsci::Graphics& g) {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        g.setColor(colors_.surface);
        g.fillRoundedRect(0.0f, 0.0f, w, h, 5.0f);
        g.setColor(colors_.border);
        g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 5.0f, 1.0f);
        gramsci::oscui::drawNetButton(g, colors_, 6.0f, (h - gramsci::oscui::kBoxH) * 0.5f, on, false);

        const float x = 6.0f + gramsci::oscui::kButtonW + 7.0f, room = w - x - 34.0f;
        std::string text = shown_prefix_.empty() ? std::string("/") : shown_prefix_;
        if (textWidth(text, 10.0f) > room) {         // keep the end, which tells prefixes apart
            while (text.size() > 1 && textWidth("..." + text, 10.0f) > room) text.erase(0, 1);
            text = "..." + text;
        }
        g.setColor(on ? colors_.text : colors_.textDim);
        drawTextCY(g, text, x, h * 0.33f, room + 4.0f, 10.0f);
        std::string count = !on ? "off" : count_ < 0 ? "" :
            std::to_string(count_) + (count_ == 1 ? " object" : " objects");
        g.setColor(colors_.textDim);
        drawTextCY(g, count, x, h * 0.70f, room + 4.0f, 9.0f);

        auto led = [&](const char* name, float cy, bool lit) {
            g.setColor(colors_.textDim);
            drawTextCY(g, name, w - 30.0f, cy, 20.0f, 8.0f);
            g.setColor(lit ? colors_.ledOn : colors_.ledOff);
            g.fillEllipse(w - 11.0f, cy - 2.5f, 5.0f, 5.0f);
        };
        led("in", h * 0.33f, in_lit_);
        led("out", h * 0.70f, out_lit_);
    }

    void mousePressed(float x, float, int, int) {
        if (x > 6.0f + gramsci::oscui::kButtonW + 4.0f) return;
        beginEdit();
        setOn(!on);
    }
};

extern "C" void setup_gr0x2eosc0x2econtrol(void) {
    GrOscControl::registerClass("gr.osc.control", false, CLASS_DEFAULT);
}
