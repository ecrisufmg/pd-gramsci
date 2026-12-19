/**
 * @file list.cpp
 * @brief gr.list (alias gr.l) - resizable list box compatible with Pd Vanilla's list box,
 *        with individual number dragging, single-element or full-list editing, themes,
 *        presets and gr.osc.control interconnection.
 */

#include "gramsci.hpp"
#include "gr_keymon.h"
#include "gr_textedit.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

class GrList : public gramsci::Object<GrList> {
public:
    std::vector<t_atom> items;

    bool dark = false;
    float font_size_arg = 0.0f;
    gramsci::Color c_bg, c_text, c_border, c_active;

    // interactive state
    bool typing = false;
    bool sel_dragging = false;
    std::string edit_text;
    size_t caret = 0;
    size_t sel_anchor = 0;
    t_clock* key_clock = nullptr;
    bool keymon_on = false;
    double last_press_t = -1e9;
    float last_press_x = -1e6f;

    int drag_item = -1;
    float drag_val = 0.0f;
    float drag_step = 1.0f;
    bool drag_moved = false;

    inline static GrList* typing_owner = nullptr;

    ~GrList() {
        if (typing_owner == this) typing_owner = nullptr;
        if (keymon_on) gr_keymon::stop();
        if (key_clock) clock_free(key_clock);
    }

    static std::string fmtFloat(float v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", static_cast<double>(v));
        return buf;
    }

    static std::string atomToString(const t_atom& a) {
        if (a.a_type == A_FLOAT) return fmtFloat(atom_getfloat(&a));
        if (a.a_type == A_SYMBOL && a.a_w.w_symbol) return a.a_w.w_symbol->s_name;
        return {};
    }

    static bool parseFloatStrict(const std::string& s, float& out) {
        if (s.empty()) return false;
        char* end = nullptr;
        double v = std::strtod(s.c_str(), &end);
        if (end == s.c_str() || *end != '\0' || !std::isfinite(v)) return false;
        out = static_cast<float>(v);
        return true;
    }

    static std::vector<t_atom> parseTextToAtoms(const std::string& s) {
        std::vector<t_atom> out;
        std::istringstream iss(s);
        std::string tok;
        while (iss >> tok) {
            t_atom a;
            float fv = 0.0f;
            if (parseFloatStrict(tok, fv)) SETFLOAT(&a, fv);
            else SETSYMBOL(&a, gensym(tok.c_str()));
            out.push_back(a);
        }
        return out;
    }

    std::string displayText() const {
        std::string out;
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) out += ' ';
            out += atomToString(items[i]);
        }
        return out;
    }

    // Returns character spans [start, end) in displayText() for each item
    std::vector<std::pair<size_t, size_t>> tokenSpans() const {
        std::vector<std::pair<size_t, size_t>> spans;
        size_t pos = 0;
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) ++pos;
            std::string tok = atomToString(items[i]);
            spans.push_back({pos, pos + tok.size()});
            pos += tok.size();
        }
        return spans;
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_bg = Color::fromHSB(0.0f, 0.0f, dark ? 0.14f : 0.96f);
        c_text = Color::fromHSB(0.0f, 0.0f, dark ? 0.92f : 0.10f);
        c_border = Color::fromHSB(0.0f, 0.0f, dark ? 0.34f : 0.65f);
        c_active = Color::fromHSB(0.58f, 0.72f, dark ? 0.92f : 0.56f);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;
        c_text = t.text;
        c_border = t.border;
        c_active = t.accent;
    }

    void setup(const gramsci::ArgParser& p) {
        float w = p.getFloat("width w", 130.0f);
        float h = p.getFloat("height h", 22.0f);
        font_size_arg = std::max(0.0f, p.getFloat("fontsize fs", 0.0f));
        setTheme(p.getBool("dark", false));
        useTheme(p);
        c_bg = colorArg(p, "bgcolor bg", c_bg);
        c_text = colorArg(p, "color textcolor fg", c_text);
        c_border = colorArg(p, "bordercolor border", c_border);
        c_active = colorArg(p, "activecolor", c_active);

        // Initial items from positional args or @value/@list
        for (const auto& av : p.positional()) {
            t_atom a;
            float fv = 0.0f;
            if (parseFloatStrict(av.raw, fv)) SETFLOAT(&a, fv);
            else SETSYMBOL(&a, gensym(av.raw.c_str()));
            items.push_back(a);
        }
        if (items.empty() && p.hasFlag("value list")) {
            items = parseTextToAtoms(p.getText("value list", ""));
        }

        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrList::onKeyPoll));
        createInlets(1);
        createOutlets(1);
        setResizable(true, 36, 18, false);
        setSize(w, h);
    }

    float fontSize(float H) const {
        if (font_size_arg > 0.0f) return font_size_arg;
        return std::clamp(H * 0.62f, 10.0f, 20.0f);
    }

    float editZoneW(float H) const {
        return std::clamp(H - 2.0f, 16.0f, 22.0f);
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float ez = editZoneW(H);
        const float textRight = std::max(10.0f, W - ez - 2.0f);
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 3.0f);

        // Pd-style clipped corner notch on bottom-right to distinguish list box
        g.setColor(typing ? c_active : c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 3.0f, typing ? 1.5f : 1.0f);
        g.fillRect(W - 4.0f, H - 4.0f, 3.0f, 3.0f);

        const std::string t = typing ? edit_text : displayText();
        const float fs = fontSize(H);
        if (typing && caret != sel_anchor) {
            const size_t s0 = std::min(caret, sel_anchor), s1 = std::max(caret, sel_anchor);
            const float sx = 6.0f + textWidth(t.substr(0, s0), fs);
            const float sw = textWidth(t.substr(s0, s1 - s0), fs);
            const float top = std::max(3.0f, H * 0.5f - fs * 0.55f);
            g.setColor(c_active.withAlpha(0.32f));
            g.fillRoundedRect(sx - 1.0f, top, std::min(sw + 2.0f, std::max(2.0f, textRight - sx)), std::min(fs * 1.1f, H - 6.0f), 2.0f);
        }
        if (!t.empty()) {
            g.setColor(c_text);
            drawTextCY(g, t, 6.0f, H * 0.5f, std::max(4.0f, textRight - 6.0f), fs);
        }
        if (typing) {
            const size_t cpos = std::min(caret, t.size());
            float cx = 6.0f + textWidth(t.substr(0, cpos), fs);
            if (cx > textRight - 1.0f) cx = textRight - 1.0f;
            const float top = std::max(3.0f, H * 0.5f - fs * 0.55f);
            g.setColor(c_active);
            g.fillRect(cx, top, 1.5f, std::min(fs * 1.1f, H - 6.0f));
        }

        // Edit mode toggle icon (pencil / crossed pencil) on the right
        const float iconSize = std::clamp(H * 0.52f, 10.0f, 14.0f);
        const float ix = W - ez * 0.5f - iconSize * 0.5f - 2.0f;
        const float iy = H * 0.5f - iconSize * 0.5f;
        g.setColor(typing ? c_active : c_text.withAlpha(0.55f));
        g.drawLucideIcon(typing ? "pencil-off" : "pencil", ix, iy, iconSize, 1.4f);
    }

    // ---------------------------------------------------------------- typing
    gramsci::TextEdit makeEdit() const { return gramsci::TextEdit{edit_text, caret, sel_anchor}; }
    void applyEdit(const gramsci::TextEdit& ed) {
        edit_text = ed.text;
        caret = ed.caret;
        sel_anchor = ed.anchor;
        repaint(gramsci::LAYER_MAIN);
    }

    void startTyping(int selectToken = -1) {
        if (typing_owner && typing_owner != this) typing_owner->confirmTyping();
        typing_owner = this;
        typing = true;
        edit_text = displayText();
        auto spans = tokenSpans();
        if (selectToken >= 0 && selectToken < static_cast<int>(spans.size())) {
            sel_anchor = spans[static_cast<size_t>(selectToken)].first;
            caret = spans[static_cast<size_t>(selectToken)].second;
        } else {
            caret = edit_text.size();
            sel_anchor = 0;
        }
        sel_dragging = false;
        if (!keymon_on && gr_keymon::start(true)) {
            keymon_on = true;
            clock_delay(key_clock, 15.0);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void stopKeyCapture() {
        if (!keymon_on) return;
        keymon_on = false;
        gr_keymon::stop();
        clock_unset(key_clock);
    }

    void confirmTyping() {
        typing = false;
        stopKeyCapture();
        if (typing_owner == this) typing_owner = nullptr;
        items = parseTextToAtoms(edit_text);
        beginEdit();
        emit();
        repaint(gramsci::LAYER_MAIN);
    }

    void cancelTyping() {
        typing = false;
        stopKeyCapture();
        if (typing_owner == this) typing_owner = nullptr;
        repaint(gramsci::LAYER_MAIN);
    }

    static void onKeyPoll(GrList* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->keymon_on || !self->typing) return;
        int code = 0;
        while (self->keymon_on && self->typing && gr_keymon::pop(code)) {
            if (code == gr_keymon::Click || code == 13 || code == 10 || code == gr_keymon::Enter) {
                self->confirmTyping();
                return;
            }
            if (code == 27) { self->cancelTyping(); return; }
            auto ed = self->makeEdit();
            if (ed.handleKey(code, false)) self->applyEdit(ed);
        }
        if (self->keymon_on && self->typing) clock_delay(self->key_clock, 15.0);
    }

    // ---------------------------------------------------------------- mouse
    int tokenAtX(float x) const {
        const float fs = fontSize(static_cast<float>(height()));
        const std::string t = displayText();
        const auto spans = tokenSpans();
        for (size_t i = 0; i < spans.size(); ++i) {
            const float x0 = 6.0f + textWidth(t.substr(0, spans[i].first), fs);
            const float x1 = 6.0f + textWidth(t.substr(0, spans[i].second), fs);
            if (x >= x0 - 3.0f && x <= x1 + 3.0f) return static_cast<int>(i);
        }
        return -1;
    }

    void mousePressed(float x, float y, int, int mods) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        if (x >= W - editZoneW(H) - 2.0f && y >= 0.0f && y <= H) {
            if (typing) confirmTyping();
            else startTyping(-1);
            return;
        }
        if (typing) {
            const float fs = fontSize(static_cast<float>(height()));
            auto ed = makeEdit();
            caret = ed.indexFromX(x - 6.0f, [&](const std::string& s) { return textWidth(s, fs); });
            if (!(mods & 1)) sel_anchor = caret;
            sel_dragging = true;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        const double now = clock_getlogicaltime();
        const bool dbl = clock_gettimesince(last_press_t) < 400.0 && std::fabs(x - last_press_x) < 6.0f;
        last_press_t = now;
        last_press_x = x;

        const int tok = tokenAtX(x);
        const bool shift = (mods & 1) != 0;
        if (dbl) {
            startTyping(tok);
            return;
        }
        if (tok >= 0 && items[static_cast<size_t>(tok)].a_type == A_FLOAT) {
            drag_item = tok;
            drag_val = atom_getfloat(&items[static_cast<size_t>(tok)]);
            drag_step = shift ? 0.01f : 1.0f;
            drag_moved = false;
            return;
        }
        if (shift || items.empty()) startTyping(-1);
        else emit();
    }

    void mouseDragged(float x, float, float, float dy, int mods) {
        if (typing && sel_dragging) {
            const float fs = fontSize(static_cast<float>(height()));
            auto ed = makeEdit();
            caret = ed.indexFromX(x - 6.0f, [&](const std::string& s) { return textWidth(s, fs); });
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (drag_item < 0 || drag_item >= static_cast<int>(items.size())) return;
        if (std::fabs(dy) < 0.01f) return;
        drag_moved = true;
        const float step = (mods & 1) ? 0.01f : drag_step;
        drag_val -= dy * step;
        SETFLOAT(&items[static_cast<size_t>(drag_item)], drag_val);
        beginEdit();
        emit();
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseReleased(float, float, int) {
        sel_dragging = false;
        if (drag_item >= 0 && !drag_moved) emit();
        drag_item = -1;
    }

    // ---------------------------------------------------------------- output & messages
    void emit() {
        if (items.empty()) outletList(0, 0, nullptr);
        else outletList(0, static_cast<int>(items.size()), items.data());
    }

    void onBang(int) { emit(); }

    void onFloat(int, float f) {
        items.resize(1);
        SETFLOAT(&items[0], f);
        emit();
        repaint(gramsci::LAYER_MAIN);
    }

    void onSymbol(int, t_symbol* s) {
        if (!s) return;
        items.resize(1);
        SETSYMBOL(&items[0], s);
        emit();
        repaint(gramsci::LAYER_MAIN);
    }

    void onList(int, int argc, t_atom* argv) {
        items.assign(argv, argv + argc);
        emit();
        repaint(gramsci::LAYER_MAIN);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "set") {
            items.assign(argv, argv + argc);
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (sel == "edit") {
            startTyping(-1);
            return;
        }
        if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        // Any other message is stored as selector + args (like Pd list box? no, selector+args if not param)
        items.clear();
        t_atom head;
        SETSYMBOL(&head, s);
        items.push_back(head);
        items.insert(items.end(), argv, argv + argc);
        emit();
        repaint(gramsci::LAYER_MAIN);
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "theme" && argc >= 1) {
            setThemeByName(atomToString(argv[0]));
            return true;
        }
        if (sel == "dark" && argc >= 1 && argv[0].a_type == A_FLOAT) {
            clearThemeName();
            setTheme(atom_getfloat(&argv[0]) != 0.0f);
            return true;
        }
        if (sel == "light" && argc >= 1 && argv[0].a_type == A_FLOAT) {
            clearThemeName();
            setTheme(atom_getfloat(&argv[0]) == 0.0f);
            return true;
        }
        if (sel == "fontsize" && argc >= 1 && argv[0].a_type == A_FLOAT) {
            font_size_arg = std::max(0.0f, atom_getfloat(&argv[0]));
            return true;
        }
        if (sel == "width" && argc >= 1 && argv[0].a_type == A_FLOAT) {
            setSize(std::max(36.0f, atom_getfloat(&argv[0])), static_cast<float>(height()));
            return true;
        }
        if (sel == "height" && argc >= 1 && argv[0].a_type == A_FLOAT) {
            setSize(static_cast<float>(width()), std::max(18.0f, atom_getfloat(&argv[0])));
            return true;
        }
        if (sel == "bgcolor" || sel == "bg") { c_bg = gramsci::Color::fromParam(argc, argv, c_bg); return true; }
        if (sel == "color" || sel == "textcolor" || sel == "fg") { c_text = gramsci::Color::fromParam(argc, argv, c_text); return true; }
        if (sel == "bordercolor" || sel == "border") { c_border = gramsci::Color::fromParam(argc, argv, c_border); return true; }
        if (sel == "activecolor") { c_active = gramsci::Color::fromParam(argc, argv, c_active); return true; }
        return false;
    }

    // ---------------------------------------------------------------- state / properties
    void saveState(StateWriter& w) {
        if (items.empty()) w.msg("items", {});
        else {
            Atoms vals;
            for (const auto& a : items) {
                if (a.a_type == A_FLOAT) vals.f(atom_getfloat(&a));
                else if (a.a_type == A_SYMBOL && a.a_w.w_symbol) vals.s(a.a_w.w_symbol->s_name);
            }
            w.msg("items", vals);
        }
    }

    void restoreState(const char* sel, int argc, t_atom* argv) {
        if (std::string(sel) != "items") return;
        items.assign(argv, argv + argc);
        repaint(gramsci::LAYER_MAIN);
    }

    void presetOutput() { emit(); }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addFloat("Font size (0 = auto)", "fontsize", font_size_arg, 0.0f, 72.0f);
        b.addFloat("Width", "width", static_cast<float>(width()), 36.0f, 1200.0f);
        b.addFloat("Height", "height", static_cast<float>(height()), 18.0f, 400.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Text", "color", c_text.toHex().c_str());
        b.addColor("Border", "bordercolor", c_border.toHex().c_str());
        b.addColor("Active border", "activecolor", c_active.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_MAIN);
    }
};

extern "C" void setup_gr0x2elist(void) {
    GrList::registerClass("gr.list");
    GrList::registerAlias("gr.l");
}
extern "C" void setup_gr0x2el(void) {
    setup_gr0x2elist();
}
