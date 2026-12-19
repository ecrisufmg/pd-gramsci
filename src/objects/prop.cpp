/**
 * @file prop.cpp
 * @brief gr.prop - view and change the properties of the gr.* object connected to its outlet
 *
 *   gr.prop [name] [@all 1] [@only name1 name2 ...]
 *
 * Two views: one property at a time, or all of them as a panel (@all 1, "all 0|1", or the icon at the right).
 * A double click on the title bar of the panel closes it.
 * The object is watched (gr-watch): changes made to it elsewhere (properties panel, mouse, messages) show up.
 * The list of properties (names, types, ranges, choices) comes from the object itself (gr-describe). A change
 * goes out as "gr-set <name> <value>". Click the name for the list, the arrows to step through it; drag a
 * number (Shift: finer), click a toggle or a choice, click a color for the palette.
 */

#include "gramsci.hpp"
#include "gr_controls.h"
#include "gr_keymon.h"
#include "gr_numedit.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>
#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#endif

class GrProp : public gramsci::Object<GrProp> {
public:
    struct Field {
        std::string kind, label, name, key, text;   // key: what is shown and typed (name without "set_")
        std::string section;                        // title of the section this field opens (else empty)
        float value = 0, min = 0, max = 0;
        std::vector<std::string> options;
    };

    static constexpr bool keepsByDefault() { return true; }
    static constexpr float kH = 20.0f, kItem = 17.0f, kArrow = 14.0f, kSize = 9.0f;
    static constexpr int kReplyId = 101, kKeyId = 102, kKeyNameId = 103, kPerColumn = 12, kSwatches = 16, kAllRows = 18;
    static constexpr float kButton = 16.0f;

    struct Cell { int field; std::string section; float x, y; };     // field < 0: a section title
    std::vector<Cell> cells;      // the panel view
    bool all = false, arg_all = false, skipping = false;
    int cols = 1;
    float pal_x = 0, pal_y = kH;
    float combo_x = 0, combo_y = kH, combo_w = 120.0f;
    std::string expect, next_section;
    std::chrono::steady_clock::time_point title_click{};      // the last click on the panel's title bar

    std::vector<Field> fields, incoming;
    std::vector<std::string> only;
    std::string wanted, target;
    int current = 0;
    bool open = false, palette = false, combo_open = false, grabbed = false, num_moved = false;
    float name_w = 90.0f, box_w = 220.0f, drag_value = 0, press_y = 0;
    gramsci::NumEdit num;
    bool num_typing = false;
    bool shift_key = false, alt_key = false, command_key = false;
    bool keymon_on = false;
    t_clock* key_clock = nullptr;
    t_symbol* reply = nullptr;
    t_clock* later = nullptr;
    gramsci::Color c_bg{0xf2, 0xf2, 0xf2}, c_border{0xc0, 0xc0, 0xc0}, c_text{0x22, 0x22, 0x22},
        c_dim{0x77, 0x77, 0x77}, c_well{0xff, 0xff, 0xff}, c_sel{0x2b, 0x7f, 0xc4}, c_selText{0xff, 0xff, 0xff};
    gramsci::controls::Ink ink_{};

    ~GrProp() {
        stopKeys();
        if (key_clock) clock_free(key_clock);
        if (later) clock_free(later);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        c_bg = t.surface;
        c_well = t.well;
        c_border = t.border;
        c_text = t.text;
        c_dim = t.textDim;
        c_sel = t.button;
        c_selText = gramsci::theme::contrastInk(t.button);
        ink_ = gramsci::controls::inkFrom(t);
    }

    static std::string key(const std::string& name) { return name.rfind("set_", 0) == 0 ? name.substr(4) : name; }

    void setup(const gramsci::ArgParser& parser) {
        for (const auto& v : parser.positional())
            if (v.is_symbol) wanted = v.s;
        std::istringstream words(parser.getText("only", ""));
        for (std::string w; words >> w;) only.push_back(w);
        box_w = parser.getFloat("width w", 220.0f);
        all = arg_all = parser.getBool("all", false);
        setSize(box_w, kH);
        setResizable(true, 90, 16, false);
        useTheme(parser);
        createInlets(1);
        createOutlets(1);
        char buf[48];
        std::snprintf(buf, sizeof buf, "gr.prop-%p", static_cast<void*>(this));
        reply = gensym(buf);
        bindExtra(buf, kReplyId);
        bindExtra("#key", kKeyId);
        bindExtra("#keyname", kKeyNameId);
        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrProp::onKeyPoll));
        later = clock_new(this, reinterpret_cast<t_method>(&GrProp::onLater));
        clock_delay(later, 50);     // after the patch has made its connections
    }

    static void onLater(GrProp* self) {
        t_object* dest = self->firstWatchTarget();
        char id[32] = "";
        if (dest) std::snprintf(id, sizeof id, "%p", static_cast<void*>(dest));
        if (self->expect != id) self->refresh();
        clock_delay(self->later, 250);
    }

    t_object* firstWatchTarget() {
        t_outlet* op = nullptr;
        t_outconnect* oc = obj_starttraverseoutlet(&hdr.pd, &op, 0);
        while (oc) {
            t_object* dest = nullptr;
            t_inlet* in = nullptr;
            int which = 0;
            oc = obj_nexttraverseoutlet(oc, &dest, &in, &which);
            if (dest && zgetfn(&dest->ob_pd, gensym("gr-watch"))) return dest;
        }
        return nullptr;
    }

    // ask the first gr.* object on the outlet, which keeps us up to date from then on
    void refresh() {
        if (t_object* dest = firstWatchTarget()) {
            char id[32];
            std::snprintf(id, sizeof id, "%p", static_cast<void*>(dest));
            expect = id;
            t_atom a;
            SETSYMBOL(&a, reply);
            pd_typedmess(&dest->ob_pd, gensym("gr-watch"), 1, &a);
            return;
        }
        fields.clear();
        target.clear();
        expect.clear();
        relayout();
    }

    void onInlet(int id, t_symbol* s, int argc, t_atom* argv) {
        if (id == kKeyNameId && argc >= 2 && argv[1].a_type == A_SYMBOL) {
            const bool down = atom_getfloat(argv) != 0.0f;
            const std::string n = argv[1].a_w.w_symbol->s_name;
            if (n == "Shift_L" || n == "Shift_R") shift_key = down;
            else if (n == "Alt_L" || n == "Alt_R" || n == "Option_L" || n == "Option_R") alt_key = down;
            else if (n == "Control_L" || n == "Control_R" || n == "Command_L" || n == "Command_R") command_key = down;
            else if (down && !keymon_on && num_typing) {
                static const char* const names[] = {"Left", "Right", "Up", "Down", "Home", "End"};
                for (int k = 0; k < 6; ++k)
                    if (n == names[k]) { numberKey(-1 - k); return; }
            }
            return;
        }
        if (id == kKeyId) {
            if (!keymon_on && argc >= 1 && argv[0].a_type == A_FLOAT && num_typing)
                numberKey(static_cast<int>(atom_getfloat(argv)));
            return;
        }
        if (id != kReplyId || !s) return;
        const std::string sel = s->s_name;
        auto str = [](const t_atom& a) { return a.a_type == A_SYMBOL ? std::string(a.a_w.w_symbol->s_name) : std::string(); };
        if (sel == "begin") {
            incoming.clear();
            next_section.clear();
            // an object we were connected to before may still be reporting: ignore it
            skipping = argc > 1 && str(argv[1]) != expect;
            if (argc && !skipping) target = str(argv[0]);
        } else if (skipping) {
            return;
        } else if (sel == "section" && argc >= 1) {
            next_section = str(argv[0]);
        } else if (sel == "field" && argc >= 6) {
            Field f;
            f.kind = str(argv[0]);
            f.label = str(argv[1]);
            f.name = str(argv[2]);
            f.key = key(f.name);
            if (argv[3].a_type == A_SYMBOL) f.text = str(argv[3]);
            else f.value = atom_getfloat(argv + 3);
            f.min = atom_getfloat(argv + 4);
            f.max = atom_getfloat(argv + 5);
            for (int i = 6; i < argc; ++i) f.options.push_back(str(argv[i]));
            if (only.empty() || std::find(only.begin(), only.end(), f.key) != only.end()) {
                f.section.swap(next_section);
                incoming.push_back(f);
            }
        } else if (sel == "end") {
            const bool same = incoming.size() == fields.size();
            fields.swap(incoming);
            if (!all) select(wanted);
            else current = std::clamp(current, 0, std::max(0, static_cast<int>(fields.size()) - 1));
            if (same) repaint(gramsci::LAYER_ALL);
            else relayout();
        }
    }

    // size and cell positions of the current view
    void relayout() {
        if (open) open = false;
        palette = false;
        combo_open = false;
        cells.clear();
        if (!all) {
            setSize(box_w, kH);
            repaint(gramsci::LAYER_ALL);
            return;
        }
        std::vector<Cell> items;
        for (size_t i = 0; i < fields.size(); ++i) {
            if (!fields[i].section.empty()) items.push_back({-1, fields[i].section, 0, 0});
            items.push_back({static_cast<int>(i), "", 0, 0});
        }
        const int n = static_cast<int>(items.size());
        cols = std::max(1, (n + kAllRows - 1) / kAllRows);
        const int per = std::max(1, (n + cols - 1) / cols);
        for (int i = 0; i < n; ++i) {
            items[static_cast<size_t>(i)].x = box_w * static_cast<float>(i / per);
            items[static_cast<size_t>(i)].y = kH + kH * static_cast<float>(i % per);
        }
        cells.swap(items);
        setSize(box_w * static_cast<float>(cols), kH + kH * static_cast<float>(n ? per : 0) + (n ? 4.0f : 0.0f));
        repaint(gramsci::LAYER_ALL);
    }

    void setAll(bool on) {
        if (on == all) return;
        all = on;
        if (!all) select(wanted);
        relayout();
        if (all) raiseSelf();      // the panel goes over the objects below
    }

    void select(const std::string& name) {
        for (size_t i = 0; i < fields.size(); ++i)
            if (fields[i].key == name || fields[i].name == name) {
                current = static_cast<int>(i);
                return;
            }
        current = std::clamp(current, 0, std::max(0, static_cast<int>(fields.size()) - 1));
    }

    Field* field() { return current >= 0 && current < static_cast<int>(fields.size()) ? &fields[static_cast<size_t>(current)] : nullptr; }

    void send() {
        Field* f = field();
        if (!f) return;
        std::vector<t_atom> a(1);
        SETSYMBOL(&a[0], gensym(f->name.c_str()));
        t_atom v;
        if (f->kind == "text" || f->kind == "color") SETSYMBOL(&v, gensym(f->text.c_str()));
        else SETFLOAT(&v, f->value);
        a.push_back(v);
        outletAnything(0, gensym("gr-set"), static_cast<int>(a.size()), a.data());
        repaint(gramsci::LAYER_MAIN);
    }

    void step(int by) {
        const int n = static_cast<int>(fields.size());
        if (!n) return;
        current = (current + by + n) % n;
        wanted = field()->key;
        beginEdit();
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ the open list
    int columns() const { return (static_cast<int>(fields.size()) + kPerColumn - 1) / kPerColumn; }

    void setOpen(bool list, bool colors, float px = 0.0f, float py = kH) {
        open = list;
        palette = colors;
        combo_open = false;
        if (all) {
            if (palette) {
                pal_x = px;
                pal_y = py;
                const float low = py + 2.0f * kItem + 6.0f;
                if (low > static_cast<float>(height())) setSize(static_cast<float>(width()), low);
                raiseSelf();
                repaint(gramsci::LAYER_ALL);
            } else {
                relayout();
            }
            return;
        }
        pal_x = 0;
        pal_y = kH;
        float w = box_w, h = kH;
        if (open) {
            const int rows = std::min(kPerColumn, static_cast<int>(fields.size()));
            w = std::max(box_w, 110.0f * static_cast<float>(columns()));
            h = kH + kItem * static_cast<float>(rows) + 4.0f;
        } else if (palette) {
            h = kH + 2.0f * kItem + 6.0f;
        }
        setSize(w, h);
        if (open || palette) raiseSelf();      // the list goes over the objects below
        repaint(gramsci::LAYER_ALL);
    }

    void openComboMenu(float px, float py, float minW) {
        Field* f = field();
        if (!f || f->options.empty()) return;
        endNumber(true);
        open = false;
        palette = false;
        combo_open = true;
        float mw = std::max(60.0f, minW);
        for (const auto& o : f->options) mw = std::max(mw, textWidth(o, kSize) + 20.0f);
        combo_w = std::ceil(mw);
        const float mh = kItem * static_cast<float>(f->options.size()) + 6.0f;
        if (all) {
            combo_x = px;
            combo_y = py;
            const float needW = std::max(static_cast<float>(width()), combo_x + combo_w + 2.0f);
            const float needH = std::max(static_cast<float>(height()), combo_y + mh + 2.0f);
            if (needW > static_cast<float>(width()) || needH > static_cast<float>(height()))
                setSize(needW, needH);
        } else {
            combo_x = std::max(0.0f, std::min(name_w, box_w - combo_w));
            combo_y = kH;
            setSize(std::max(box_w, combo_x + combo_w), kH + mh);
        }
        raiseSelf();
        repaint(gramsci::LAYER_ALL);
    }

    void onResized(int w, int h) {
        if (open || palette || combo_open) return;
        if (!all) {
            if (h == static_cast<int>(kH)) box_w = static_cast<float>(w);
            return;
        }
        box_w = std::max(90.0f, static_cast<float>(w) / static_cast<float>(cols));
        relayout();
    }
    void savedSize(int& w, int& h) const {      // the width of one column, whatever the view
        w = static_cast<int>(box_w);
        h = static_cast<int>(kH);
    }

    static const char* swatch(int i) {
        static const char* const c[kSwatches] = {"#ffffff", "#d9d9d9", "#8c8c8c", "#222222", "#b1282f", "#d9534f",
            "#e6772e", "#e3b341", "#7cb342", "#2e9e6b", "#2aa7b8", "#2b7fc4", "#4057b2", "#7e57c2", "#c2569b", "#7a5c45"};
        return c[i];
    }

    // ------------------------------------------------------------------ number editing
    void startKeys() {
        stopKeys();
        if (needsKeyCapture() && gr_keymon::start(false)) {
            keymon_on = true;
            if (key_clock) clock_delay(key_clock, 15.0);
        }
    }

    void stopKeys() {
        if (!keymon_on) return;
        keymon_on = false;
        gr_keymon::stop();
        if (key_clock) clock_unset(key_clock);
    }

    static void onKeyPoll(GrProp* self) {
        gramsci::StateLock lk(self->stateMutex());
        int code = 0;
        while (self->keymon_on && gr_keymon::pop(code)) self->numberKey(code);
        if (self->keymon_on && self->key_clock) clock_delay(self->key_clock, 15.0);
    }

    void heldModifiers(bool& shift, bool& alt, bool& command) const {
        shift = shift_key;
        alt = alt_key;
        command = command_key;
#ifdef __APPLE__
        const CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
        shift = shift || (flags & kCGEventFlagMaskShift);
        alt = alt || (flags & kCGEventFlagMaskAlternate);
        command = command || (flags & (kCGEventFlagMaskCommand | kCGEventFlagMaskControl));
#endif
    }

    void startNumber() {
        Field* f = field();
        if (!f || (f->kind != "float" && f->kind != "int")) return;
        num = gramsci::NumEdit{};
        if (f->max > f->min) {
            num.min_val = f->min;
            num.max_val = f->max;
        }
        num.value = f->value;
        if (f->kind == "int") {
            num.quantize = 2;
            num.decimals = 0;
        }
        num_typing = true;
        num.beginTyping();
        startKeys();
        repaint(gramsci::LAYER_MAIN);
    }

    void endNumber(bool keep) {
        if (!num_typing) return;
        num_typing = false;
        stopKeys();
        Field* f = field();
        if (keep && f && num.commit()) {
            f->value = num.outValue();
            beginEdit();
            send();
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void numberKey(int code) {
        if (!num_typing) return;
        using namespace gr_keymon;
        bool shift, alt, command;
        heldModifiers(shift, alt, command);
        if (code == 10 || code == 13) return endNumber(true);
        if (code == 27) return endNumber(false);
        if (code == Click) return endNumber(true);
        if (code == 8 || code == 127) num.backspace();
        else if (code == Left) num.moveCaret("Left", command);
        else if (code == Right) num.moveCaret("Right", command);
        else if (code == Home) num.moveCaret("Home", command);
        else if (code == End) num.moveCaret("End", command);
        else if (code == Up || code == Down) {
            num.step(code == Up ? 1 : -1, shift, alt);
            if (Field* f = field()) {
                f->value = num.outValue();
                beginEdit();
                send();
            }
        } else if (code > 0 && code < 128 && std::strchr("0123456789.-eE", code)) {
            num.typeChar(static_cast<char>(code));
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void mousePressed(float x, float y, int, int mods) {
        if (combo_open) {
            Field* f = field();
            const float mh = f ? kItem * static_cast<float>(f->options.size()) + 6.0f : 0.0f;
            const bool inside = f && x >= combo_x && x <= combo_x + combo_w && y >= combo_y && y < combo_y + mh;
            const int k = static_cast<int>((y - combo_y - 3.0f) / kItem);
            relayout();
            if (inside && f && k >= 0 && k < static_cast<int>(f->options.size())) {
                f->value = static_cast<float>(k);
                beginEdit();
                send();
            }
            return;
        }
        if (open) {
            if (y > kH) {
                const int col = static_cast<int>(x / (static_cast<float>(width()) / static_cast<float>(columns())));
                const int i = col * kPerColumn + static_cast<int>((y - kH - 2.0f) / kItem);
                if (i >= 0 && i < static_cast<int>(fields.size())) {
                    current = i;
                    wanted = field()->key;
                    beginEdit();
                }
            }
            setOpen(false, false);
            return;
        }
        if (palette) {
            if (y >= pal_y && x >= pal_x && x < pal_x + box_w) {
                const int i = static_cast<int>((y - pal_y - 3.0f) / kItem) * 8 + static_cast<int>((x - pal_x) / (box_w / 8.0f));
                if (field() && i >= 0 && i < kSwatches) {
                    field()->text = swatch(i);
                    setOpen(false, false);
                    send();
                    return;
                }
            }
            setOpen(false, false);
            return;
        }
        endNumber(true);
        grabbed = false;
        num_moved = false;
        press_y = y;
        if (y < kH && x >= static_cast<float>(width()) - kButton) {      // the icon: the other view
            beginEdit();
            setAll(!all);
            refresh();
            return;
        }
        if (all && y < kH) {                         // double click on the title bar: close the panel
            // Pd reports it (mods & 4); PlugData does not, so the clicks are also timed
            const auto now = std::chrono::steady_clock::now();
            const bool twice = (mods & 4) || now - title_click < std::chrono::milliseconds(400);
            title_click = now;
            if (twice) {
                beginEdit();
                setAll(false);
                refresh();
                return;
            }
        }
        refresh();                                   // the object may have changed meanwhile
        if (all) {
            for (const auto& c : cells)
                if (c.field >= 0 && x >= c.x && x < c.x + box_w && y >= c.y && y < c.y + kH) {
                    current = c.field;
                    wanted = field()->key;
                    if (x - c.x >= std::floor(box_w * 0.48f)) press(mods, c.x + name_w, c.y + kH, box_w - name_w - 4.0f);
                    return;
                }
            return;
        }
        if (!field()) return;
        if (x < kArrow) step(y < kH * 0.5f ? -1 : 1);
        else if (x < name_w) setOpen(true, false);
        else press(mods, 0.0f, kH, box_w - name_w - kButton);
    }

    // a click on the value of the current field
    void press(int /*mods*/, float px, float py, float valW) {
        Field* f = field();
        if (!f) return;
        grabbed = true;
        if (f->kind == "bool") {
            f->value = f->value != 0.0f ? 0.0f : 1.0f;
            send();
        } else if (f->kind == "combo" && !f->options.empty()) {
            grabbed = false;
            openComboMenu(px, py, valW);
            return;
        } else if (f->kind == "color") {
            setOpen(false, true, all ? px - name_w : px, py);
        }
        drag_value = f->value;
    }

    void mouseDragged(float x, float y, float, float dy, int mods) {
        Field* f = field();
        if (!f || !grabbed || open || palette || combo_open || num_typing || x < 0 || (f->kind != "float" && f->kind != "int")) return;
        if (!num_moved && std::abs(y - press_y) < 2.0f && std::abs(dy) < 1.0f) return;
        num_moved = true;
        const float range = f->max - f->min;
        float unit = f->kind == "int" ? 1.0f : (range > 0.0f && range <= 100000.0f ? range / 200.0f : 1.0f);
        if (mods & 1) unit *= 0.1f;
        drag_value -= dy * unit;
        if (range > 0.0f) drag_value = std::clamp(drag_value, f->min, f->max);
        float v = drag_value;
        if (f->kind == "int") v = std::round(v);
        else {
            const float grid = std::pow(10.0f, std::floor(std::log10(std::max(1e-6f, unit))));
            v = std::round(v / grid) * grid;
        }
        if (v != f->value) {
            f->value = v;
            send();
        }
    }

    void mouseReleased(float, float, int) {
        Field* f = field();
        const bool was_click = grabbed && !num_moved;
        grabbed = false;
        num_moved = false;
        if (was_click && f && (f->kind == "float" || f->kind == "int") && !open && !palette && !combo_open) {
            startNumber();
        }
    }

    std::string valueText(const Field& f) const {
        char b[32];
        if (f.kind == "text" || f.kind == "color") return f.text;
        if (f.kind == "combo") {
            const int i = static_cast<int>(f.value);
            return i >= 0 && i < static_cast<int>(f.options.size()) ? f.options[static_cast<size_t>(i)] : "";
        }
        std::snprintf(b, sizeof b, "%.6g", f.value);
        return b;
    }

    void drawValue(gramsci::Graphics& g, const Field& f, int idx, float left, float top, float wide) {
        const float cy = top + kH * 0.5f;
        const bool typing = num_typing && idx == current;
        g.setColor(c_well);
        g.fillRoundedRect(left, top + 2.0f, wide, kH - 4.0f, 3.0f);
        if (typing) {
            g.setColor(c_sel);
            g.strokeRoundedRect(left + 0.5f, top + 2.5f, wide - 1.0f, kH - 5.0f, 3.0f, 1.0f);
        }
        const float x = left + 5.0f, room = wide - 7.0f;
        if (f.kind == "bool") {
            g.setColor(c_border);
            g.strokeRoundedRect(x, cy - 6.0f, 12.0f, 12.0f, 3.0f, 1.0f);
            if (f.value != 0.0f) {
                g.setColor(c_sel);
                g.fillRoundedRect(x + 2.0f, cy - 4.0f, 8.0f, 8.0f, 2.0f);
            }
        } else if (f.kind == "color") {
            g.setColor(gramsci::Color::fromHex(f.text));
            g.fillRoundedRect(x, cy - 6.0f, room - 2.0f, 12.0f, 3.0f);
            g.setColor(c_border);
            g.strokeRoundedRect(x, cy - 6.0f, room - 2.0f, 12.0f, 3.0f, 1.0f);
        } else if (f.kind == "combo" && !f.options.empty()) {
            g.setColor(c_text);
            drawTextCY(g, valueText(f), x, cy, std::max(8.0f, room - 14.0f), kSize);
            gramsci::controls::chevron(g, left + wide - 8.0f, cy, ink_);
        } else if (typing) {
            const std::string& t = num.buffer;
            const int hl = (num.replace_on_type || num.caret >= static_cast<int>(t.size())) ? -1 : num.caret;
            float tx = x;
            size_t first = 0;
            while (static_cast<int>(first) < num.caret &&
                   textWidth(t.substr(first, static_cast<size_t>(num.caret) - first + 1), kSize) > room - 4.0f)
                ++first;
            for (size_t c = first; c < t.size(); ++c) {
                const std::string one = t.substr(c, 1);
                const float cw_char = textWidth(one, kSize);
                if (tx + cw_char > left + wide - 2.0f) break;
                const bool lit = static_cast<int>(c) == hl || num.replace_on_type;
                if (lit) {
                    g.setColor(c_sel);
                    g.fillRect(tx, cy - 6.0f, cw_char, 12.0f);
                }
                g.setColor(lit ? c_selText : c_text);
                drawTextCY(g, one, tx, cy, cw_char + 3.0f, kSize);
                tx += cw_char;
            }
            if (!num.replace_on_type && num.caret >= static_cast<int>(t.size())) {
                g.setColor(c_sel);
                g.fillRect(tx, cy - 6.0f, std::min(5.0f, left + wide - tx - 2.0f), 12.0f);
            }
        } else {
            g.setColor(f.kind == "text" ? c_dim : c_text);
            drawTextCY(g, valueText(f), x, cy, room, kSize);
        }
    }

    void draw(gramsci::Graphics& g) {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 5.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 5.0f, 1.0f);

        name_w = std::floor(box_w * 0.48f);
        const float cy = kH * 0.5f;
        const float icon_x = w - kButton;

        if (all) {
            g.setColor(c_text);
            drawTextCY(g, target.empty() ? "no object" : target, 7.0f, cy, icon_x - 9.0f, kSize);
            if (!open) {
                g.setColor(c_dim);
                g.drawLucideIcon("chevrons-down-up", icon_x + 2.0f, cy - 6.0f, 12.0f, 1.4f, false);
            }
            for (const auto& c : cells) {
                if (c.field < 0) {
                    g.setColor(c_dim);
                    drawTextCY(g, c.section, c.x + 7.0f, c.y + kH * 0.5f + 2.0f, box_w - 10.0f, kSize - 1.0f);
                    g.setColor(c_border);
                    g.drawLine(c.x + 5.0f, c.y + 1.5f, c.x + box_w - 5.0f, c.y + 1.5f, 1.0f);
                    continue;
                }
                const Field& f = fields[static_cast<size_t>(c.field)];
                g.setColor(c_text);
                drawTextCY(g, f.key, c.x + 7.0f, c.y + kH * 0.5f, name_w - 9.0f, kSize);
                drawValue(g, f, c.field, c.x + name_w, c.y, box_w - name_w - 4.0f);
            }
        } else {
            const Field* f = current < static_cast<int>(fields.size()) && current >= 0 ? &fields[static_cast<size_t>(current)] : nullptr;
            // the two arrows: previous and next property
            g.setColor(c_dim);
            g.drawLine(4.0f, cy - 3.0f, 7.0f, cy - 6.0f, 1.2f);
            g.drawLine(7.0f, cy - 6.0f, 10.0f, cy - 3.0f, 1.2f);
            g.drawLine(4.0f, cy + 3.0f, 7.0f, cy + 6.0f, 1.2f);
            g.drawLine(7.0f, cy + 6.0f, 10.0f, cy + 3.0f, 1.2f);

            g.setColor(f ? c_text : c_dim);
            drawTextCY(g, f ? f->key : (wanted.empty() ? "no object" : wanted), kArrow, cy, name_w - kArrow, kSize);
            if (f) drawValue(g, *f, current, name_w, 0.0f, box_w - name_w - kButton);
            if (!open) {      // the open list is wider and has no button
                g.setColor(c_dim);
                g.drawLucideIcon("rows-3", box_w - kButton + 2.0f, cy - 6.0f, 12.0f, 1.4f, false);
            }
        }

        if (open) {
            const float cw = w / static_cast<float>(std::max(1, columns()));
            for (size_t i = 0; i < fields.size(); ++i) {
                const float x = cw * static_cast<float>(static_cast<int>(i) / kPerColumn);
                const float y = kH + 2.0f + kItem * static_cast<float>(static_cast<int>(i) % kPerColumn);
                const bool sel = static_cast<int>(i) == current;
                if (sel) {
                    g.setColor(c_sel);
                    g.fillRoundedRect(x + 2.0f, y, cw - 4.0f, kItem, 3.0f);
                }
                g.setColor(sel ? c_selText : c_text);
                drawTextCY(g, fields[i].key, x + 7.0f, y + kItem * 0.5f, cw - 9.0f, kSize);
            }
        } else if (combo_open) {
            if (const Field* f = field()) {
                const float mh = kItem * static_cast<float>(f->options.size()) + 6.0f;
                g.setColor(c_bg);
                g.fillRoundedRect(combo_x, combo_y, combo_w, mh, 4.0f);
                g.setColor(c_border);
                g.strokeRoundedRect(combo_x + 0.5f, combo_y + 0.5f, combo_w - 1.0f, mh - 1.0f, 4.0f, 1.0f);
                for (size_t i = 0; i < f->options.size(); ++i) {
                    const float y = combo_y + 3.0f + kItem * static_cast<float>(i);
                    const bool sel = static_cast<int>(i) == static_cast<int>(f->value);
                    if (sel) {
                        g.setColor(c_sel);
                        g.fillRoundedRect(combo_x + 3.0f, y, combo_w - 6.0f, kItem, 3.0f);
                    }
                    g.setColor(sel ? c_selText : c_text);
                    drawTextCY(g, f->options[i], combo_x + 8.0f, y + kItem * 0.5f, combo_w - 14.0f, kSize);
                }
            }
        } else if (palette) {
            if (all) {
                g.setColor(c_bg);
                g.fillRoundedRect(pal_x + 1.0f, pal_y, box_w - 2.0f, 2.0f * kItem + 5.0f, 4.0f);
                g.setColor(c_border);
                g.strokeRoundedRect(pal_x + 1.0f, pal_y, box_w - 2.0f, 2.0f * kItem + 5.0f, 4.0f, 1.0f);
            }
            for (int i = 0; i < kSwatches; ++i) {
                const float cw = box_w / 8.0f;
                g.setColor(gramsci::Color::fromHex(swatch(i)));
                g.fillRoundedRect(pal_x + cw * static_cast<float>(i % 8) + 3.0f,
                                  pal_y + 4.0f + kItem * static_cast<float>(i / 8), cw - 6.0f, kItem - 3.0f, 3.0f);
            }
        }
    }

    void onBang(int) { refresh(); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "all") {
            beginEdit();
            setAll(argc == 0 || atom_getfloat(argv) != 0.0f);
            refresh();
        } else if (sel == "name" && argc > 0 && argv[0].a_type == A_SYMBOL) {
            wanted = argv[0].a_w.w_symbol->s_name;
            refresh();
        } else if (sel == "value" && argc > 0) {
            refresh();
            Field* f = field();
            if (!f) return;
            if (f->kind == "text" || f->kind == "color") f->text = gramsci::atomsToText(argc, argv);
            else f->value = atom_getfloat(argv);
            send();
        } else if (sel == "next") {
            step(1);
        } else if (sel == "prev") {
            step(-1);
        }
    }

    void saveState(StateWriter& w) {
        if (!wanted.empty()) w.msg("name", Atoms().s(wanted));
        if (all != arg_all) w.msg("all", Atoms().f(all ? 1.0f : 0.0f));
    }
    void restoreState(const char* selector, int argc, t_atom* argv) {
        if (std::string(selector) == "name" && argc > 0 && argv[0].a_type == A_SYMBOL)
            wanted = argv[0].a_w.w_symbol->s_name;
        else if (std::string(selector) == "all" && argc > 0)
            setAll(atom_getfloat(argv) != 0.0f);
    }
    void savePreset(StateWriter&) {}

    void declareProperties(PropertyBuilder& b) {
        b.section("Appearance");
        themeProperty(b);
    }
};

extern "C" void setup_gr0x2eprop(void) {
    GrProp::registerClass("gr.prop");
}
