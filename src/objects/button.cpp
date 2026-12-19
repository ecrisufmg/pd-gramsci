/**
 * @file button.cpp
 * @brief Modern button and toggle button for Pure Data and PlugData
 *
 * Supports:
 *  - Modes: momentary push button (@mode mom) and toggle (@mode toggle)
 *  - Official Lucide icons (@icon play, @icon stop, @icon power, etc.)
 *  - Text labels (@text "Play" or positional symbol)
 *  - Icon-only, text-only, or icon + text side-by-side
 *  - Visual styles: solid, outline, and ghost
 *  - Configurable corner radius (@radius, @pill)
 *  - Hover and active pressed feedback
 *  - Color themes (@theme, [theme name(, [; gramsci-theme name() or own light/dark colors
 *  - Resizable with responsive geometry
 */

#include "gramsci.hpp"
#include <string>
#include <vector>
#include <algorithm>

class PxButton : public gramsci::Object<PxButton> {
public:
    enum class Mode { Momentary, Toggle };
    enum class Style { Solid, Outline, Ghost };

    Mode mode = Mode::Momentary;
    Style style = Style::Solid;

    bool is_pressed = false;
    bool toggle_state = false;
    int output_mode = 0;      // 0 auto (bang if momentary, float if toggle), 1 bang, 2 float
    bool dark = false;
    float on_val = 1.0f;
    float off_val = 0.0f;
    std::string trigger = "down"; // down, up

    std::string text;
    std::string icon_name;
    float corner_radius = 4.0f;
    bool pill_shape = false;

    gramsci::Color c_bg;
    gramsci::Color c_bg_active;
    gramsci::Color c_border;
    gramsci::Color c_fg;
    gramsci::Color c_fg_active;
    gramsci::Color c_border_outline;
    gramsci::Color c_surface;   // behind outline and ghost buttons, painted only if a theme asks for it
    bool show_bg = false;

    bool emitsBang() const { return output_mode == 1 || (output_mode == 0 && mode == Mode::Momentary); }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_bg             = Color::fromHSB(0.0f, 0.0f, dark ? 0.22f : 0.90f);
        c_bg_active      = Color::fromHSB(0.58f, dark ? 0.68f : 0.70f, dark ? 0.88f : 0.60f);
        c_border         = Color::fromHSB(0.0f, 0.0f, dark ? 0.28f : 0.75f);
        c_border_outline = Color::fromHSB(0.0f, 0.0f, dark ? 0.45f : 0.60f);
        c_fg             = dark ? Color(0xEE, 0xEE, 0xEE) : Color(0x22, 0x22, 0x22);
        c_fg_active      = Color::fromHSB(0.0f, 0.0f, 0.98f);
        show_bg          = false;
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark             = t.dark();
        show_bg          = t.background;
        c_surface        = t.surface;
        c_bg             = t.raised;
        c_bg_active      = t.button;
        c_border         = t.border;
        c_border_outline = gramsci::Color::lerp(t.border, t.textDim, 0.5f);
        c_fg             = t.text;
        c_fg_active      = gramsci::theme::contrastInk(t.button);
    }

    void setup(const gramsci::ArgParser& parser) {
        if (parser.getString("mode m", "mom") == "toggle" || parser.hasFlag("toggle")) mode = Mode::Toggle;
        if (parser.hasFlag("bang")) output_mode = 1;
        if (parser.hasFlag("float")) output_mode = 2;
        const std::string out = parser.getString("output", "");
        if (out == "bang") output_mode = 1;
        else if (out == "float") output_mode = 2;

        const std::string st = parser.getString("style", "solid");
        style = st == "outline" ? Style::Outline : st == "ghost" ? Style::Ghost : Style::Solid;

        pill_shape = parser.hasFlag("pill capsule") && parser.getBool("pill capsule", true);
        corner_radius = parser.getFloat("radius r", 4.0f);

        text = parser.getText("text label", "");
        icon_name = parser.getString("icon", "");

        // Positionals: words are the text; a number is the initial toggle state
        std::vector<std::string> words;
        for (const auto& v : parser.positional()) {
            if (v.is_symbol) words.push_back(v.raw);
            else if (mode == Mode::Toggle) toggle_state = (v.f != 0.0f);
        }
        if (text.empty()) text = gramsci::joinWords(words);

        // Default dimensions based on contents
        float defW = 64.0f;
        float defH = 24.0f;
        if (!text.empty() && !icon_name.empty()) {
            defW = std::max(74.0f, textWidth(text, 10.0f) + 40.0f);
        } else if (!text.empty()) {
            defW = std::max(48.0f, textWidth(text, 10.0f) + 20.0f);
        } else if (!icon_name.empty()) {
            defW = 26.0f;
            defH = 26.0f;
        }

        setResizable(true, 18, 18, false);
        setSize(parser.getFloat("width w", defW), parser.getFloat("height h", defH));

        setTheme(parser.getBool("dark", false));
        useTheme(parser);
        // explicit colors win over the theme
        c_bg        = colorArg(parser, "bg bgcolor", c_bg);
        c_bg_active = colorArg(parser, "accent activecolor", c_bg_active);
        c_border    = colorArg(parser, "border bordercolor", c_border);
        c_border_outline = colorArg(parser, "border bordercolor", c_border_outline);
        c_fg        = colorArg(parser, "fg textcolor color", c_fg);
        c_fg_active = colorArg(parser, "fgactive", c_fg_active);

        on_val = parser.getFloat("val onval", 1.0f);
        off_val = parser.getFloat("offval", 0.0f);
        trigger = parser.getString("trigger", "down");

        createInlets(1);
        createOutlets(1);
    }

    void onResized(int, int) {
        repaint(gramsci::LAYER_MAIN);
    }

    void mousePressed(float /*x*/, float /*y*/, int /*btn*/, int /*mods*/) {
        is_pressed = true;
        if (mode == Mode::Momentary) {
            if (trigger == "down") {
                emit();
            }
        } else { // Toggle
            toggle_state = !toggle_state;
            emitToggle();
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseReleased(float x, float y, int /*mods*/) {
        if (!is_pressed) return;
        is_pressed = false;
        if (mode == Mode::Momentary) {
            if (trigger == "up") {
                // releasing outside the button cancels
                if (x >= 0.0f && y >= 0.0f && x <= static_cast<float>(width()) && y <= static_cast<float>(height())) emit();
            } else if (!emitsBang()) {
                outletFloat(0, off_val);
            }
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void emit() {
        if (emitsBang()) {
            outletBang(0);
        } else {
            outletFloat(0, on_val);
        }
    }

    void emitToggle() {
        if (emitsBang()) {
            outletBang(0);
        } else {
            outletFloat(0, toggle_state ? on_val : off_val);
        }
    }

    void draw(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        float r = pill_shape ? std::min(w, h) * 0.5f : std::min(corner_radius, std::min(w, h) * 0.5f);

        bool active = (mode == Mode::Toggle) ? toggle_state : is_pressed;

        // a solid button is its own background; the other styles need the theme surface under the text
        if (show_bg && style != Style::Solid) {
            g.setColor(c_surface);
            g.fillRoundedRect(0.0f, 0.0f, w, h, r + 1.0f);
        }

        // Background fill
        if (active) {
            g.setColor(c_bg_active);
            g.fillRoundedRect(1.0f, 1.0f, w - 2.0f, h - 2.0f, r);
        } else if (style == Style::Solid) {
            g.setColor(c_bg);
            g.fillRoundedRect(1.0f, 1.0f, w - 2.0f, h - 2.0f, r);
        }

        // Border
        if (style != Style::Ghost || active) {
            g.setColor(active ? c_bg_active : style == Style::Outline ? c_border_outline : c_border);
            g.strokeRoundedRect(1.0f, 1.0f, w - 2.0f, h - 2.0f, r, 1.0f);
        }

        // Foreground content (icon, text)
        gramsci::Color current_fg = active ? c_fg_active : c_fg;
        g.setColor(current_fg);

        float icon_sz = std::clamp(std::min(w, h) - 8.0f, 10.0f, 18.0f);
        float fs = std::min(h * 0.55f, 10.0f);

        if (!icon_name.empty() && !text.empty()) {
            float tw = textWidth(text, fs);
            float total_w = icon_sz + 6.0f + tw;
            float start_x = std::max(4.0f, (w - total_w) * 0.5f);
            float icon_y = (h - icon_sz) * 0.5f;

            g.drawLucideIcon(icon_name, start_x, icon_y, icon_sz, 1.5f, active);
            drawTextCY(g, text, start_x + icon_sz + 6.0f, h * 0.5f, tw + 4.0f, fs);
        } else if (!icon_name.empty()) {
            float icon_x = (w - icon_sz) * 0.5f;
            float icon_y = (h - icon_sz) * 0.5f;
            g.drawLucideIcon(icon_name, icon_x, icon_y, icon_sz, 1.5f, active);
        } else if (!text.empty()) {
            float tw = textWidth(text, fs);
            float text_x = std::max(4.0f, (w - tw) * 0.5f);
            drawTextCY(g, text, text_x, h * 0.5f, tw + 4.0f, fs);
        }
    }

    void onBang(int) {
        if (mode == Mode::Momentary) {
            emit();
        } else {
            toggle_state = !toggle_state;
            emitToggle();
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void onFloat(int, float f) {
        if (mode == Mode::Momentary) {
            emit();
        } else {
            toggle_state = (f != 0.0f);
            emitToggle();
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void onSymbol(int, t_symbol* s) {
        if (s && s->s_name) {
            text = s->s_name;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;

        if (sel == "set" && argc > 0) {
            toggle_state = (atom_getfloat(&argv[0]) != 0.0f);
            repaint(gramsci::LAYER_MAIN);
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "text") { text = gramsci::atomsToText(argc, argv); return true; }
        if (sel == "icon") {
            icon_name = gramsci::atomsToText(argc, argv);
            if (icon_name == "none") icon_name.clear();
            return true;
        }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "mode") {
            if (argv[0].a_type == A_SYMBOL && std::string(atom_getsymbol(&argv[0])->s_name) == "mom") mode = Mode::Momentary;
            else mode = gramsci::choiceIndex(argc, argv, {"momentary", "toggle"}, mode == Mode::Toggle) ? Mode::Toggle : Mode::Momentary;
        } else if (sel == "output") output_mode = gramsci::choiceIndex(argc, argv, {"auto", "bang", "float"}, output_mode);
        else if (sel == "trigger") trigger = gramsci::choiceIndex(argc, argv, {"down", "up"}, trigger == "up") ? "up" : "down";
        else if (sel == "onval") on_val = v;
        else if (sel == "offval") off_val = v;
        else if (sel == "style")
            style = static_cast<Style>(gramsci::choiceIndex(argc, argv, {"solid", "outline", "ghost"}, static_cast<int>(style)));
        else if (sel == "pill") pill_shape = (v != 0.0f);
        else if (sel == "radius") corner_radius = std::max(0.0f, v);
        else if (sel == "dark") {
            clearThemeName();
            setTheme(v != 0.0f);
        }
        else if (sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "accent") c_bg_active = Color::fromParam(argc, argv, c_bg_active);
        else if (sel == "border") c_border = c_border_outline = Color::fromParam(argc, argv, c_border);
        else if (sel == "fg") c_fg = Color::fromParam(argc, argv, c_fg);
        else if (sel == "fgactive") c_fg_active = Color::fromParam(argc, argv, c_fg_active);
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        if (mode == Mode::Toggle) w.msg("set", {toggle_state ? 1.0f : 0.0f});
    }
    // a bang would act as a click: only a state that the outlet can carry is sent
    void presetOutput() {
        if (mode == Mode::Toggle && !emitsBang()) emitToggle();
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addCombo("Mode", "mode", mode == Mode::Toggle, {"momentary", "toggle"});
        b.addCombo("Output", "output", output_mode, {"auto", "bang", "float"});
        b.addCombo("Momentary trigger", "trigger", trigger == "up", {"down", "up"});
        b.addFloat("On value", "onval", on_val);
        b.addFloat("Off value", "offval", off_val);

        b.section("Content");
        b.addText("Text", "text", text.c_str());
        b.addText("Lucide icon", "icon", icon_name.c_str());

        b.section("Appearance");
        themeProperty(b);
        b.addCombo("Style", "style", static_cast<int>(style), {"solid", "outline", "ghost"});
        b.addBool("Pill shape", "pill", pill_shape);
        b.addFloat("Corner radius", "radius", corner_radius, 0.0f, 100.0f);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bg", c_bg.toHex().c_str());
        b.addColor("Active", "accent", c_bg_active.toHex().c_str());
        b.addColor("Border", "border", (style == Style::Outline ? c_border_outline : c_border).toHex().c_str());
        b.addColor("Text and icon", "fg", c_fg.toHex().c_str());
        b.addColor("Text when active", "fgactive", c_fg_active.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2ebutton(void) {
    PxButton::registerClass("gr.button");
}
