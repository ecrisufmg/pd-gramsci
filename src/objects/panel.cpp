/**
 * @file panel.cpp
 * @brief gr.panel: a themed background for Pure Data and PlugData
 *
 * A rectangle that follows the library's themes (and the light and dark schemes), with:
 *  - a fill given by a role of the theme (surface, well, raised...), a color or none
 *  - borders: one for all sides and, optionally, one per side, each with a style (solid, dashed, dotted, double,
 *    none), a width and a color; rounded corners when the four sides are the same solid border (or none)
 *  - a title and a subtitle, with the red "gr." of the library's names (@wordmark 1)
 *
 * Put it before (under) the objects that sit on it. In Pd Vanilla only the small square at its top left corner
 * selects it, as with [cnv], so the objects on it can be selected and clicked (@handle 0: the whole panel).
 *
 * Colors are role names (surface, surface2, surface3, well, raised, border, grid, text, textdim, accent,
 * onaccent, button, slider, led, ledon, ledoff, graph, wave, playhead, rechead, play, pause, rec, vu, gap, brand) or #RRGGBB.
 */

#include "gramsci.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

class PxPanel : public gramsci::Object<PxPanel> {
public:
    using Color = gramsci::Color;

    struct Border {
        std::string style = "none";
        float width = 1.0f;
        std::string color = "border";
        bool operator==(const Border& o) const { return style == o.style && width == o.width && color == o.color; }
    };

    static constexpr int kSides = 4;                 // top, right, bottom, left
    static constexpr int kHandle = 14;

    gramsci::theme::Theme look_;
    std::string fill_ = "surface";
    std::string fill_custom_ = "#2D2F32";
    std::string border_text_ = "none";               // "<style> <width> <color>", for the four sides
    std::string border_custom_ = "#5E6267";
    std::string side_text_[kSides];                  // per side; empty: as border_text_
    float radius_ = 0.0f, padding_ = 10.0f;
    std::string label_, sublabel_;
    float label_size_ = 13.0f, sub_size_ = 11.0f;
    std::string label_color_ = "text", sub_color_ = "textdim";
    std::string align_ = "left", valign_ = "center", sublayout_ = "below";
    bool wordmark_ = false, handle_ = true;

    static const char* sideName(int i) {
        static const char* const names[kSides] = {"top", "right", "bottom", "left"};
        return names[i];
    }

    void onTheme(const gramsci::theme::Theme& t) { look_ = t; }

    void setup(const gramsci::ArgParser& p) {
        float w = p.getFloat("width w", p.getPositionalFloat(0, 200.0f));
        float h = p.getFloat("height h", p.getPositionalFloat(1, 120.0f));
        fill_ = p.getText("fill bg", fill_);
        if (!fill_.empty() && fill_[0] == '#') fill_custom_ = fill_;
        border_text_ = p.getText("border", border_text_);
        {
            const Border b = parseBorder(border_text_, Border{});
            if (!b.color.empty() && b.color[0] == '#') border_custom_ = b.color;
        }
        for (int i = 0; i < kSides; ++i) side_text_[i] = p.getText(sideName(i), "");
        radius_ = std::max(0.0f, p.getFloat("radius r", 0.0f));
        padding_ = std::max(0.0f, p.getFloat("padding pad", 10.0f));
        label_ = p.getText("label title", "");
        sublabel_ = p.getText("sublabel subtitle", "");
        label_size_ = std::clamp(p.getFloat("labelsize", 13.0f), 6.0f, 96.0f);
        sub_size_ = std::clamp(p.getFloat("sublabelsize", 11.0f), 6.0f, 96.0f);
        label_color_ = p.getText("labelcolor", label_color_);
        sub_color_ = p.getText("sublabelcolor subcolor", sub_color_);
        align_ = choice(p.getString("align", "left"), {"left", "center", "right"}, "left");
        valign_ = choice(p.getString("valign", "center"), {"top", "center", "bottom"}, "center");
        sublayout_ = choice(p.getString("sublayout", "below"), {"below", "right"}, "below");
        wordmark_ = p.getBool("wordmark", false);
        handle_ = p.getBool("handle", true);

        // the colors before a theme applies (@light asks for the light ones); then as the other objects
        if (const gramsci::theme::Theme* t = gramsci::theme::builtin(
                p.getBool("light", false) ? "light" : gramsci::theme::kDefaultTheme)) {
            look_ = *t;
            noteDarkLook(t->dark());
        }
        useTheme(p);

        setResizable(true, 16, 16, false);
        setHandleOnly(handle_ ? kHandle : 0);
        keepWithPatch(p);                       // colors and borders set in the properties are saved with the patch
        setSize(w, h);

        const std::string receive = p.getString("receive", "");
        if (!receive.empty()) bindExtra(receive.c_str(), kReceive);
        createInlets(1);
        createOutlets(0);
    }

    static constexpr int kReceive = 100;

    static std::string choice(const std::string& v, std::initializer_list<const char*> all, const char* fallback) {
        for (const char* a : all)
            if (v == a) return v;
        return fallback;
    }

    // ------------------------------------------------------------- colors and borders
    // false: nothing to paint
    bool resolve(const std::string& spec, Color& out) const {
        if (spec.empty() || spec == "none" || spec == "0") return false;
        if (spec[0] == '#') { out = Color::fromHex(spec); return true; }
        const auto& t = look_;
        if (spec == "surface") out = t.surface;
        else if (spec == "surface2") out = t.surface2;
        else if (spec == "surface3") out = t.surface3;
        else if (spec == "well") out = t.well;
        else if (spec == "raised") out = t.raised;
        else if (spec == "border") out = t.border;
        else if (spec == "grid") out = t.grid;
        else if (spec == "text") out = t.text;
        else if (spec == "textdim") out = t.textDim;
        else if (spec == "accent") out = t.accent;
        else if (spec == "onaccent") out = t.onAccent;
        else if (spec == "button") out = t.button;
        else if (spec == "slider") out = t.slider;
        else if (spec == "led") out = t.led;
        else if (spec == "ledon" || spec == "led-on") out = t.ledOn;
        else if (spec == "ledoff" || spec == "led-off") out = t.ledOff;
        else if (spec == "graph") out = t.graph;
        else if (spec == "wave") out = t.wave;
        else if (spec == "playhead") out = t.playhead;
        else if (spec == "rechead") out = t.rechead;
        else if (spec == "play") out = t.play;
        else if (spec == "pause") out = t.pause;
        else if (spec == "rec") out = t.rec;
        else if (spec == "vu") out = t.vu;
        else if (spec == "gap") out = t.hasGap ? t.gap : t.surface;
        else if (spec == "brand") out = gramsci::theme::brandRed(t.dark());
        else return false;
        return true;
    }

    // words in any order: a style, a number (the width) and a color
    static Border parseBorder(const std::string& text, Border b) {
        std::istringstream in(text);
        bool style = false;
        for (std::string w; in >> w;) {
            if (w == "none" || w == "solid" || w == "dashed" || w == "dotted" || w == "double") {
                b.style = w;
                style = true;
                continue;
            }
            char* end = nullptr;
            const float v = std::strtof(w.c_str(), &end);
            if (end != w.c_str() && *end == '\0') {
                b.width = std::clamp(v, 0.0f, 64.0f);
                if (!style && b.style == "none" && b.width > 0.0f) b.style = "solid";
            } else {
                b.color = w;
                if (!style && b.style == "none") b.style = "solid";
            }
        }
        return b;
    }

    Border side(int i) const {
        const Border all = parseBorder(border_text_, Border{});
        return side_text_[i].empty() ? all : parseBorder(side_text_[i], all);
    }

    // ------------------------------------------------------------- drawing
    void drawSide(gramsci::Graphics& g, int i, const Border& b, float w, float h) const {
        Color color;
        if (b.style == "none" || b.width <= 0.0f || !resolve(b.color, color)) return;
        const bool horizontal = i == 0 || i == 2;
        const float length = horizontal ? w : h, t = b.width;
        // a strip `thick` wide, `inset` away from the edge, from `at` for `run` pixels along the side
        auto strip = [&](float at, float run, float inset, float thick) {
            run = std::min(run, length - at);
            if (run <= 0.0f) return;
            if (i == 0) g.fillRect(at, inset, run, thick);
            else if (i == 2) g.fillRect(at, h - inset - thick, run, thick);
            else if (i == 3) g.fillRect(inset, at, thick, run);
            else g.fillRect(w - inset - thick, at, thick, run);
        };
        g.setColor(color);
        if (b.style == "solid") {
            strip(0.0f, length, 0.0f, t);
        } else if (b.style == "double") {
            const float line = std::max(1.0f, std::floor(t / 3.0f));
            const float gap = std::max(1.0f, t - 2.0f * line);
            strip(0.0f, length, 0.0f, line);
            strip(0.0f, length, line + gap, line);
        } else if (b.style == "dashed") {
            const float dash = 3.0f * t + 4.0f, step = dash + 2.0f * t + 2.0f;
            for (float at = 0.0f; at < length; at += step) strip(at, dash, 0.0f, t);
        } else {                                   // dotted
            for (float at = 0.0f; at < length; at += 2.0f * t + 1.0f) {
                if (t < 3.0f) { strip(at, t, 0.0f, t); continue; }
                const float x = i == 3 ? 0.0f : i == 1 ? w - t : at;
                const float y = i == 0 ? 0.0f : i == 2 ? h - t : at;
                g.fillEllipse(x, y, t, t);
            }
        }
    }

    // where "gr." starts a name
    static std::vector<size_t> wordmarks(const std::string& line) {
        std::vector<size_t> out;
        for (size_t at = line.find("gr."); at != std::string::npos; at = line.find("gr.", at + 3)) {
            const unsigned char before = at == 0 ? ' ' : static_cast<unsigned char>(line[at - 1]);
            if (before < 128 && !std::isalnum(before)) out.push_back(at);
        }
        return out;
    }

    void drawLine(gramsci::Graphics& g, const std::string& text, float x, float cy, float size, const Color& color) {
        auto piece = [&](const std::string& part, float at, const Color& c) {
            g.setColor(c);
            drawTextCY(g, part, x + at, cy, textWidth(part, size) + 4.0f, size);
        };
        if (!wordmark_) { piece(text, 0.0f, color); return; }
        size_t from = 0;
        for (const size_t mark : wordmarks(text)) {
            if (mark > from) piece(text.substr(from, mark - from), textWidth(text.substr(0, from), size), color);
            piece("gr.", textWidth(text.substr(0, mark), size), gramsci::theme::brandRed(darkBehindText()));
            from = mark + 3;
        }
        if (from < text.size()) piece(text.substr(from), textWidth(text.substr(0, from), size), color);
    }

    bool darkBehindText() const {
        Color c;
        if (!resolve(fill_, c)) return look_.dark();
        return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b < 128.0f;
    }

    void draw(gramsci::Graphics& g) {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        Border b[kSides];
        for (int i = 0; i < kSides; ++i) b[i] = side(i);
        const bool uniform = b[0] == b[1] && b[0] == b[2] && b[0] == b[3];
        const bool rounded = radius_ > 0.0f && uniform && (b[0].style == "solid" || b[0].style == "none");
        const float radius = std::min(radius_, std::min(w, h) * 0.5f);

        Color fill;
        if (resolve(fill_, fill)) {
            g.setColor(fill);
            if (radius > 0.0f) g.fillRoundedRect(0.0f, 0.0f, w, h, radius);
            else g.fillRect(0.0f, 0.0f, w, h);
        }
        Color line;
        if (rounded && b[0].style == "solid" && b[0].width > 0.0f && resolve(b[0].color, line)) {
            const float t = b[0].width;
            g.setColor(line);
            g.strokeRoundedRect(t * 0.5f, t * 0.5f, w - t, h - t, std::max(0.0f, radius - t * 0.5f), t);
        } else if (!rounded) {
            for (int i = 0; i < kSides; ++i) drawSide(g, i, b[i], w, h);
        }

        if (label_.empty() && sublabel_.empty()) return;
        const float left = padding_ + (b[3].style == "none" ? 0.0f : b[3].width);
        const float right = padding_ + (b[1].style == "none" ? 0.0f : b[1].width);
        const float lw = label_.empty() ? 0.0f : textWidth(label_, label_size_);
        const float sw = sublabel_.empty() ? 0.0f : textWidth(sublabel_, sub_size_);
        const bool beside = sublayout_ == "right" && !label_.empty() && !sublabel_.empty();
        const float lh = label_.empty() ? 0.0f : shownFontSize(label_size_) * 1.35f;
        const float sh = sublabel_.empty() ? 0.0f : shownFontSize(sub_size_) * 1.35f;
        const float total = beside ? std::max(lh, sh) : lh + sh;
        float top = (h - total) * 0.5f;
        if (valign_ == "top") top = padding_ * 0.5f;
        else if (valign_ == "bottom") top = h - total - padding_ * 0.5f;
        auto xFor = [&](float tw) {
            if (align_ == "center") return std::max(left, (w - tw) * 0.5f);
            if (align_ == "right") return std::max(left, w - tw - right);
            return left;
        };
        Color lc = look_.text, sc = look_.textDim;
        resolve(label_color_, lc);
        resolve(sub_color_, sc);
        if (beside) {
            const float gap = 18.0f, x = xFor(lw + gap + sw), cy = top + total * 0.5f;
            drawLine(g, label_, x, cy, label_size_, lc);
            drawLine(g, sublabel_, x + lw + gap, cy, sub_size_, sc);
            return;
        }
        if (!label_.empty()) drawLine(g, label_, xFor(lw), top + lh * 0.5f, label_size_, lc);
        if (!sublabel_.empty()) drawLine(g, sublabel_, xFor(sw), top + lh + sh * 0.5f, sub_size_, sc);
    }

    void onResized(int, int) { repaint(gramsci::LAYER_ALL); }

    // ------------------------------------------------------------- messages and properties
    static std::string textOf(int argc, const t_atom* argv) { return gramsci::atomsToText(argc, argv); }

    static const std::vector<const char*>& fillRoles() {
        static const std::vector<const char*> roles = {
            "none", "surface", "surface2", "surface3", "well", "raised", "border", "grid", "text",
            "textdim", "accent", "onaccent", "button", "slider", "led", "ledon", "ledoff", "graph", "wave", "playhead",
            "rechead", "play", "pause", "rec", "vu", "gap", "brand", "custom"};
        return roles;
    }

    static const std::vector<const char*>& borderRoles() {
        static const std::vector<const char*> roles = {
            "surface", "surface2", "surface3", "well", "raised", "border", "grid", "text",
            "textdim", "accent", "onaccent", "button", "slider", "led", "ledon", "ledoff", "graph", "wave", "playhead",
            "rechead", "play", "pause", "rec", "vu", "gap", "brand", "custom"};
        return roles;
    }

    static const std::vector<const char*>& borderStyles() {
        static const std::vector<const char*> styles = {"none", "solid", "dashed", "dotted", "double"};
        return styles;
    }

    static int findIndex(const std::vector<const char*>& list, const std::string& v, int fallback) {
        for (size_t i = 0; i < list.size(); ++i)
            if (v == list[i]) return static_cast<int>(i);
        return fallback;
    }

    int fillRoleIndex() const {
        if (fill_.empty() || fill_ == "0") return 0;
        const auto& roles = fillRoles();
        return findIndex(roles, fill_, static_cast<int>(roles.size()) - 1);
    }

    int borderStyleIndex() const {
        return findIndex(borderStyles(), parseBorder(border_text_, Border{}).style, 0);
    }

    int borderRoleIndex() const {
        const auto& roles = borderRoles();
        return findIndex(roles, parseBorder(border_text_, Border{}).color, static_cast<int>(roles.size()) - 1);
    }

    static std::string formatBorder(const Border& b) {
        char wbuf[32];
        std::snprintf(wbuf, sizeof wbuf, "%g", static_cast<double>(std::clamp(b.width, 0.0f, 64.0f)));
        return b.style + " " + wbuf + " " + (b.color.empty() ? std::string("border") : b.color);
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        const std::string value = textOf(argc, argv);
        const float v = argc > 0 && argv[0].a_type == A_FLOAT ? atom_getfloat(argv) : 0.0f;
        auto pick = [&](const std::vector<const char*>& list, std::string& out) {
            if (argc > 0 && argv[0].a_type == A_FLOAT)            // a combo sends the index
                out = list[static_cast<size_t>(std::clamp(static_cast<int>(v), 0, static_cast<int>(list.size()) - 1))];
            else {
                for (const char* a : list)
                    if (value == a) { out = value; return; }
            }
        };
        if (sel == "label" || sel == "title") label_ = value;
        else if (sel == "sublabel" || sel == "subtitle") sublabel_ = value;
        else if (sel == "fill" || sel == "bg") {
            fill_ = value;
            if (!fill_.empty() && fill_[0] == '#') fill_custom_ = fill_;
        } else if (sel == "fill_role") {
            std::string chosen;
            pick(fillRoles(), chosen);
            if (!chosen.empty()) fill_ = (chosen == "custom") ? fill_custom_ : chosen;
        } else if (sel == "fill_custom") {
            if (!value.empty() && value[0] == '#') {
                const bool changed = (value != fill_custom_);
                fill_custom_ = value;
                if ((!restoringState() && changed) || (!fill_.empty() && fill_[0] == '#')) fill_ = fill_custom_;
            }
        } else if (sel == "border") {
            border_text_ = value.empty() ? "none" : value;
            const Border b = parseBorder(border_text_, Border{});
            if (!b.color.empty() && b.color[0] == '#') border_custom_ = b.color;
        } else if (sel == "border_style") {
            Border b = parseBorder(border_text_, Border{});
            pick(borderStyles(), b.style);
            border_text_ = formatBorder(b);
        } else if (sel == "border_width" && argc >= 1) {
            Border b = parseBorder(border_text_, Border{});
            b.width = std::clamp(v, 0.0f, 64.0f);
            border_text_ = formatBorder(b);
        } else if (sel == "border_role") {
            Border b = parseBorder(border_text_, Border{});
            std::string chosen;
            pick(borderRoles(), chosen);
            if (!chosen.empty()) {
                b.color = (chosen == "custom") ? border_custom_ : chosen;
                border_text_ = formatBorder(b);
            }
        } else if (sel == "border_custom") {
            if (!value.empty() && value[0] == '#') {
                Border b = parseBorder(border_text_, Border{});
                const bool changed = (value != border_custom_);
                border_custom_ = value;
                if ((!restoringState() && changed) || (!b.color.empty() && b.color[0] == '#')) {
                    b.color = border_custom_;
                    border_text_ = formatBorder(b);
                }
            }
        } else if (sel == "top") side_text_[0] = value;
        else if (sel == "right") side_text_[1] = value;
        else if (sel == "bottom") side_text_[2] = value;
        else if (sel == "left") side_text_[3] = value;
        else if (sel == "labelcolor") label_color_ = value;
        else if (sel == "sublabelcolor" || sel == "subcolor") sub_color_ = value;
        else if (sel == "align") pick({"left", "center", "right"}, align_);
        else if (sel == "valign") pick({"top", "center", "bottom"}, valign_);
        else if (sel == "sublayout") pick({"below", "right"}, sublayout_);
        else if (argc < 1) return false;
        else if (sel == "radius") radius_ = std::max(0.0f, v);
        else if (sel == "padding") padding_ = std::max(0.0f, v);
        else if (sel == "labelsize") label_size_ = std::clamp(v, 6.0f, 96.0f);
        else if (sel == "sublabelsize") sub_size_ = std::clamp(v, 6.0f, 96.0f);
        else if (sel == "wordmark") wordmark_ = v != 0.0f;
        else if (sel == "handle") {
            handle_ = v != 0.0f;
            setHandleOnly(handle_ ? kHandle : 0);
        } else if (sel == "size" && argc >= 2) setSize(v, atom_getfloat(argv + 1));
        else if (sel == "width") setSize(std::clamp(v, 16.0f, 4096.0f), static_cast<float>(height()));
        else if (sel == "height") setSize(static_cast<float>(width()), std::clamp(v, 16.0f, 4096.0f));
        else return false;
        return true;
    }

    void onBang(int) { repaint(gramsci::LAYER_ALL); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        std::string sel = s->s_name;
        if (sel == "set" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
            sel = atom_getsymbol(argv)->s_name;
            --argc;
            ++argv;
        }
        if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_ALL);
        else pd_error(this, "gr.panel: no method for '%s'", sel.c_str());
    }

    void onInlet(int id, t_symbol* s, int argc, t_atom* argv) {
        if (id == kReceive) onAnything(0, s, argc, argv);
    }

    static constexpr bool keepsByDefault() { return true; }

    bool savesProperty(const std::string& method) const {
        return method != "width" && method != "height";
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Panel");
        b.addInt("Width", "width", width(), 16, 4096);
        b.addInt("Height", "height", height(), 16, 4096);
        b.addText("Title", "label", label_.c_str());
        b.addText("Subtitle", "sublabel", sublabel_.c_str());
        b.addCombo("Fill (theme role)", "fill_role", fillRoleIndex(), fillRoles());
        b.addColor("Fill custom color", "fill_custom", fill_custom_.c_str());
        b.addFloat("Corner radius", "radius", radius_, 0.0f, 200.0f);

        b.section("Borders");
        const Border all = parseBorder(border_text_, Border{});
        b.addCombo("Style", "border_style", borderStyleIndex(), borderStyles());
        b.addFloat("Width", "border_width", all.width, 0.0f, 64.0f);
        b.addCombo("Color (theme role)", "border_role", borderRoleIndex(), borderRoles());
        b.addColor("Custom color", "border_custom", border_custom_.c_str());
        b.addText("Top (style width color)", "top", side_text_[0].c_str());
        b.addText("Right (style width color)", "right", side_text_[1].c_str());
        b.addText("Bottom (style width color)", "bottom", side_text_[2].c_str());
        b.addText("Left (style width color)", "left", side_text_[3].c_str());

        b.section("Text");
        b.addFloat("Title size", "labelsize", label_size_, 6.0f, 96.0f);
        b.addFloat("Subtitle size", "sublabelsize", sub_size_, 6.0f, 96.0f);
        b.addText("Title color", "labelcolor", label_color_.c_str());
        b.addText("Subtitle color", "sublabelcolor", sub_color_.c_str());
        b.addCombo("Alignment", "align", align_ == "center" ? 1 : align_ == "right" ? 2 : 0, {"left", "center", "right"});
        b.addCombo("Vertical", "valign", valign_ == "top" ? 0 : valign_ == "bottom" ? 2 : 1, {"top", "center", "bottom"});
        b.addCombo("Subtitle place", "sublayout", sublayout_ == "right" ? 1 : 0, {"below", "right"});
        b.addFloat("Padding", "padding", padding_, 0.0f, 200.0f);
        b.addBool("Red \"gr.\" in names", "wordmark", wordmark_);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Select by the corner (Vanilla)", "handle", handle_);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2epanel(void) {
    PxPanel::registerClass("gr.panel");
}
