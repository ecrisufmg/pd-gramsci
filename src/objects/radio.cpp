/**
 * @file radio.cpp
 * @brief gr.radio - one choice among labelled options, in a row or a column
 *
 *   gr.radio [label ...] [@items a b c] [@vert 1]
 *
 *   float / index <n>, <label>   select and output    set <n>   select, no output
 *   bang   output again          next, prev           items <label ...>
 *
 * Outlet 0: the index (from 0). Outlet 1: the label.
 */

#include "gramsci.hpp"
#include "gr_controls.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

class GrRadio : public gramsci::Object<GrRadio> {
public:
    static constexpr float kRow = 18.0f, kDot = 6.0f, kGap = 12.0f, kSize = 9.0f, kLead = 18.0f;

    std::vector<std::string> items;
    int current = 0;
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
        current = clampIndex(static_cast<int>(parser.getFloat("index value", 0.0f)));
        ink = gramsci::controls::inkFrom(gramsci::theme::Theme{});
        useTheme(parser);
        setResizable(true, 30, 16, false);
        setSize(parser.getFloat("width w", natural(true)), parser.getFloat("height h", natural(false)));
        createInlets(1);
        createOutlets(2);
    }

    int clampIndex(int i) const { return std::clamp(i, 0, std::max(0, static_cast<int>(items.size()) - 1)); }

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

    // option i: its left edge, centre line and clickable width; extra room is shared out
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

    void select(int i, bool out) {
        current = clampIndex(i);
        repaint(gramsci::LAYER_MAIN);
        if (out) emit();
    }
    void emit() {
        if (items.empty()) return;
        outletSymbol(1, gensym(items[static_cast<size_t>(current)].c_str()));
        outletFloat(0, static_cast<float>(current));
    }

    void mousePressed(float px, float py, int, int) {
        for (size_t i = 0; i < items.size(); ++i) {
            float x, cy, w;
            place(i, x, cy, w);
            const float half = vertical ? static_cast<float>(height()) / static_cast<float>(items.size()) * 0.5f
                                        : static_cast<float>(height());
            if (px >= x - 2.0f && px <= x + w + 2.0f && std::abs(py - cy) <= half) {
                select(static_cast<int>(i), true);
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
            gramsci::controls::radioDot(g, x + kDot + 1.0f, cy, kDot, static_cast<int>(i) == current, ink);
            g.setColor(ink.text);
            drawTextCY(g, items[i], x + kLead, cy, w - kLead + 4.0f, kSize);
        }
    }

    void onFloat(int, float f) { select(static_cast<int>(f), true); }
    void onBang(int) { emit(); }
    void onSymbol(int, t_symbol* s) {
        for (size_t i = 0; i < items.size(); ++i)
            if (items[i] == s->s_name) return select(static_cast<int>(i), true);
    }
    static bool hasLoadbang() { return true; }      // @loadbang 1

    void setItems(int argc, t_atom* argv) {
        items.clear();
        for (int i = 0; i < argc; ++i) items.push_back(word(argv[i]));
        current = clampIndex(current);
        setSize(natural(true), natural(false));
        repaint(gramsci::LAYER_ALL);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        const int n = static_cast<int>(items.size());
        if (sel == "set" && argc > 0) select(static_cast<int>(atom_getfloat(argv)), false);
        else if (sel == "index" && argc > 0) select(static_cast<int>(atom_getfloat(argv)), true);
        else if (sel == "next" && n) select((current + 1) % n, true);
        else if (sel == "prev" && n) select((current + n - 1) % n, true);
        else if (sel == "items" && argc > 0) {
            beginEdit();
            setItems(argc, argv);
        } else if (sel == "vert" && argc > 0) {
            vertical = atom_getfloat(argv) != 0.0f;
            setSize(natural(true), natural(false));
            repaint(gramsci::LAYER_ALL);
        }
    }

    void saveState(StateWriter& w) {
        Atoms a;
        for (const auto& it : items) a.s(it);
        w.msg("items", a);
        w.msg("set", {static_cast<float>(current)});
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

extern "C" void setup_gr0x2eradio(void) {
    GrRadio::registerClass("gr.radio");
}
