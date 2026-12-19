/**
 * @file checkbox.cpp
 * @brief gr.checkbox - multi-selection checkboxes with labels, in a row or a column
 *
 *   gr.checkbox [label ...] [@items a b c] [@vert 1] [@value 0 1 0]
 *
 *   list <0/1 ...>          set all states and output     set <0/1 ...>   set, no output
 *   item <idx> <0/1>        set one box and output        setitem <idx> <0/1>  no output
 *   float <idx> / <label>   toggle one box and output     all <0/1>       set all
 *   bang                    output current state          items <label ...>
 *
 * Outlet 0: list of 0/1 states. Outlet 1: list of checked labels.
 */

#include "gramsci.hpp"
#include "gr_controls.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

class GrCheckbox : public gramsci::Object<GrCheckbox> {
public:
    static constexpr float kRow = 18.0f, kBox = 12.0f, kGap = 12.0f, kSize = 9.0f, kLead = 18.0f;

    std::vector<std::string> items;
    std::vector<int> states;
    bool vertical = false;
    gramsci::controls::Ink ink;
    gramsci::Color c_bg;

    void onTheme(const gramsci::theme::Theme& t) {
        ink = gramsci::controls::inkFrom(t);
        c_bg = t.surface;
    }

    static std::string word(const t_atom& a) {
        if (a.a_type == A_FLOAT) {
            char b[32];
            std::snprintf(b, sizeof b, "%g", atom_getfloat(const_cast<t_atom*>(&a)));
            return b;
        }
        return a.a_type == A_SYMBOL ? a.a_w.w_symbol->s_name : "";
    }

    void setup(const gramsci::ArgParser& parser) {
        for (const auto& v : parser.positional()) items.push_back(v.raw);
        for (const auto& v : parser.getValues("items")) items.push_back(v.raw);
        if (items.empty()) items = {"A", "B", "C"};
        vertical = parser.getBool("vert vertical", false);
        states.assign(items.size(), 0);
        const auto init_vals = parser.getFloatList("value val");
        for (size_t i = 0; i < init_vals.size() && i < states.size(); ++i) {
            states[i] = (init_vals[i] != 0.0f) ? 1 : 0;
        }
        ink = gramsci::controls::inkFrom(gramsci::theme::Theme{});
        useTheme(parser);
        setResizable(true, 30, 16, false);
        setSize(parser.getFloat("width w", natural(true)), parser.getFloat("height h", natural(false)));
        createInlets(1);
        createOutlets(2);
    }

    float itemWidth(size_t i) const { return kLead + textWidth(items[i], kSize); }

    float natural(bool wide) const {
        float longest = 0.0f, sum = 0.0f;
        for (size_t i = 0; i < items.size(); ++i) {
            longest = std::max(longest, itemWidth(i));
            sum += itemWidth(i) + (i ? kGap : 0.0f);
        }
        if (wide) return std::ceil(vertical ? longest : sum) + 4.0f;
        return vertical ? kRow * static_cast<float>(items.size()) : kRow + 2.0f;
    }

    void place(size_t i, float& x, float& cy, float& w) const {
        if (vertical) {
            const float rh = static_cast<float>(height()) / static_cast<float>(items.size());
            x = 2.0f;
            cy = rh * (static_cast<float>(i) + 0.5f);
            w = static_cast<float>(width()) - 4.0f;
            return;
        }
        const float extra = items.size() > 1
            ? std::max(0.0f, static_cast<float>(width()) - natural(true)) / static_cast<float>(items.size() - 1) : 0.0f;
        x = 2.0f;
        for (size_t k = 0; k < i; ++k) x += itemWidth(k) + kGap + extra;
        cy = static_cast<float>(height()) * 0.5f;
        w = itemWidth(i);
    }

    void emit() {
        if (items.empty()) return;
        Atoms vals, labels;
        for (size_t i = 0; i < items.size(); ++i) {
            vals.f(static_cast<float>(states[i]));
            if (states[i]) labels.s(items[i]);
        }
        outletList(1, static_cast<int>(labels.v.size()), labels.v.data());
        outletList(0, static_cast<int>(vals.v.size()), vals.v.data());
    }

    void toggleIndex(int idx, bool out) {
        if (idx < 0 || idx >= static_cast<int>(states.size())) return;
        states[static_cast<size_t>(idx)] = states[static_cast<size_t>(idx)] ? 0 : 1;
        repaint(gramsci::LAYER_MAIN);
        if (out) emit();
    }

    void setOne(int idx, int val, bool out) {
        if (idx < 0 || idx >= static_cast<int>(states.size())) return;
        states[static_cast<size_t>(idx)] = val ? 1 : 0;
        repaint(gramsci::LAYER_MAIN);
        if (out) emit();
    }

    void setAll(int argc, t_atom* argv, bool out) {
        for (size_t i = 0; i < states.size(); ++i) {
            if (static_cast<int>(i) < argc) states[i] = (atom_getfloat(&argv[i]) != 0.0f) ? 1 : 0;
        }
        repaint(gramsci::LAYER_MAIN);
        if (out) emit();
    }

    void mousePressed(float px, float py, int, int) {
        for (size_t i = 0; i < items.size(); ++i) {
            float x, cy, w;
            place(i, x, cy, w);
            const float half = vertical ? static_cast<float>(height()) / static_cast<float>(items.size()) * 0.5f
                                        : static_cast<float>(height());
            if (px >= x - 2.0f && px <= x + w + 2.0f && std::abs(py - cy) <= half) {
                toggleIndex(static_cast<int>(i), true);
                return;
            }
        }
    }

    void draw(gramsci::Graphics& g) {
        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, static_cast<float>(width()), static_cast<float>(height()), 5.0f);
        for (size_t i = 0; i < items.size(); ++i) {
            float x, cy, w;
            place(i, x, cy, w);
            gramsci::controls::check(g, x + 2.0f, cy - kBox * 0.5f, kBox, states[i] != 0, ink);
            g.setColor(ink.text);
            drawTextCY(g, items[i], x + kLead, cy, w - kLead + 4.0f, kSize);
        }
    }

    void onFloat(int, float f) { toggleIndex(static_cast<int>(f), true); }
    void onBang(int) { emit(); }
    void onList(int, int argc, t_atom* argv) { setAll(argc, argv, true); }

    void onSymbol(int, t_symbol* s) {
        if (!s) return;
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i] == s->s_name) { toggleIndex(static_cast<int>(i), true); return; }
        }
    }

    static bool hasLoadbang() { return true; }

    void setItems(int argc, t_atom* argv) {
        items.clear();
        for (int i = 0; i < argc; ++i) items.push_back(word(argv[i]));
        if (items.empty()) items = {"A"};
        states.assign(items.size(), 0);
        setSize(natural(true), natural(false));
        repaint(gramsci::LAYER_ALL);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "set" && argc > 0) setAll(argc, argv, false);
        else if (sel == "item" && argc >= 2) setOne(static_cast<int>(atom_getfloat(&argv[0])), atom_getfloat(&argv[1]) != 0.0f ? 1 : 0, true);
        else if (sel == "setitem" && argc >= 2) setOne(static_cast<int>(atom_getfloat(&argv[0])), atom_getfloat(&argv[1]) != 0.0f ? 1 : 0, false);
        else if (sel == "toggle" && argc > 0) toggleIndex(static_cast<int>(atom_getfloat(&argv[0])), true);
        else if (sel == "all" && argc > 0) {
            const int v = atom_getfloat(&argv[0]) != 0.0f ? 1 : 0;
            std::fill(states.begin(), states.end(), v);
            repaint(gramsci::LAYER_MAIN);
            emit();
        } else if (sel == "clear") {
            std::fill(states.begin(), states.end(), 0);
            repaint(gramsci::LAYER_MAIN);
            emit();
        } else if (sel == "items" && argc > 0) {
            beginEdit();
            setItems(argc, argv);
        } else if (sel == "vert" && argc > 0) {
            vertical = atom_getfloat(&argv[0]) != 0.0f;
            setSize(natural(true), natural(false));
            repaint(gramsci::LAYER_ALL);
        } else {
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i] == sel) {
                    if (argc > 0) setOne(static_cast<int>(i), atom_getfloat(&argv[0]) != 0.0f ? 1 : 0, true);
                    else toggleIndex(static_cast<int>(i), true);
                    return;
                }
            }
        }
    }

    void saveState(StateWriter& w) {
        Atoms a, s;
        for (size_t i = 0; i < items.size(); ++i) {
            a.s(items[i]);
            s.f(static_cast<float>(states[i]));
        }
        w.msg("items", a);
        w.msg("set", s);
    }
    void presetOutput() { emit(); }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addBool("Vertical", "vert", vertical);
        std::string all;
        for (const auto& it : items) all += (all.empty() ? "" : " ") + it;
        b.addText("Options", "items", all.c_str());
        b.section("Appearance");
        themeProperty(b);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || argc < 1) return;
        gramsci::StateLock lk(stateMutex());
        onAnything(0, gensym(method), argc, argv);
    }
};

extern "C" void setup_gr0x2echeckbox(void) {
    GrCheckbox::registerClass("gr.checkbox");
}
