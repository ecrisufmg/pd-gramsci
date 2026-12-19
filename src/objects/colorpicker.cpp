/**
 * @file colorpicker.cpp
 * @brief Modern 2D HSV color picker for Pure Data and PlugData
 *
 * Supports:
 *  - 2D Saturation-Value plane + 1D Hue spectrum slider
 *  - Real-time swatch preview with live Hexadecimal readout (#RRGGBB)
 *  - Multiple output formats:
 *      * Outlet 0: list [R, G, B] (0..1 normalized, or 0..255 if @norm 0)
 *      * Outlet 1: symbol hex (#RRGGBB)
 *      * Outlet 2: list [H, S, V] (0..1)
 *  - Input via RGB list, HSV list, Hex symbol or float (hue); "set" changes without output
 *  - Resizable with responsive layout
 *  - Themes (gr_theme.h): @theme and [theme name( color the panel, the frames and the text
 */

#include "gramsci.hpp"
#include <string>
#include <vector>
#include <cmath>
#include <algorithm>
#include <sstream>
#include <iomanip>

class PxColorpicker : public gramsci::Object<PxColorpicker> {
public:
    static constexpr bool hasLoadbang() { return true; }
    float hue = 0.58f; // 0..1
    float sat = 0.70f; // 0..1
    float val = 0.85f; // 0..1
    bool normalized = true; // 0..1 vs 0..255 for RGB
    bool dark = true;
    gramsci::Color c_bg, c_text;
    gramsci::Color c_frame, c_swatch_frame;     // outlines of the plane and hue bar, and of the swatch

    enum class DragTarget { None, SvBox, HueBar };
    DragTarget drag_target = DragTarget::None;

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.surface;
        c_text = t.text;
        c_frame = c_swatch_frame = t.border;
    }

    void setup(const gramsci::ArgParser& parser) {
        float w = parser.getFloat("width w", 160.0f);
        float h = parser.getFloat("height h", 120.0f);
        setSize(w, h);
        setResizable(true, 100, 80, false);

        normalized = parser.getBool("norm normalized", true);
        setTheme(parser.getBool("dark", true));
        useTheme(parser);
        c_bg = colorArg(parser, "bgcolor bg", c_bg);
        c_text = colorArg(parser, "textcolor fg", c_text);

        // Initial color from flags or positional
        if (parser.hasFlag("hsv")) {
            auto hsv = parser.getFloatList("hsv");
            if (hsv.size() >= 3) {
                hue = std::clamp(hsv[0], 0.0f, 1.0f);
                sat = std::clamp(hsv[1], 0.0f, 1.0f);
                val = std::clamp(hsv[2], 0.0f, 1.0f);
            }
        } else if (parser.hasFlag("rgb")) {
            auto rgb = parser.getFloatList("rgb");
            if (rgb.size() >= 3) {
                setRgb(rgb[0], rgb[1], rgb[2], false);
            }
        } else if (parser.hasFlag("hex")) {
            setHex(parser.getString("hex"), false);
        } else if (parser.positionalCount() >= 3) {
            float r = parser.getPositionalFloat(0, 0.2f);
            float g = parser.getPositionalFloat(1, 0.4f);
            float b = parser.getPositionalFloat(2, 0.8f);
            setRgb(r, g, b, false);
        }

        createInlets(1);
        createOutlets(3); // 0: RGB list, 1: Hex symbol, 2: HSV list
    }

    void onResized(int, int) {
        repaint(gramsci::LAYER_MAIN);
    }

    void setTheme(bool isDark) {
        dark = isDark;
        c_bg   = dark ? gramsci::Color(0x26, 0x26, 0x26) : gramsci::Color(0xF0, 0xF0, 0xF0);
        c_text = dark ? gramsci::Color(0xF0, 0xF0, 0xF0) : gramsci::Color(0x22, 0x22, 0x22);
        c_frame = gramsci::Color(0, 0, 0, 160);
        c_swatch_frame = gramsci::Color(0, 0, 0, 120);
    }

    void setHsv(float h, float s, float v, bool emit) {
        hue = std::clamp(h, 0.0f, 1.0f);
        sat = std::clamp(s, 0.0f, 1.0f);
        val = std::clamp(v, 0.0f, 1.0f);
        repaint(gramsci::LAYER_MAIN);
        if (emit) output();
    }

    // With norm 1, values above 1 are taken as 0..255; with norm 0 the input is always 0..255
    void setRgb(float r, float g, float b, bool emit) {
        if (!normalized || r > 1.0f || g > 1.0f || b > 1.0f) {
            r /= 255.0f; g /= 255.0f; b /= 255.0f;
        }
        setRgb01(r, g, b, emit);
    }

    void setRgb01(float r, float g, float b, bool emit) {
        float h = 0.0f, s = 0.0f, v = 0.0f;
        gramsci::Color::rgbToHsb(std::clamp(r, 0.0f, 1.0f), std::clamp(g, 0.0f, 1.0f), std::clamp(b, 0.0f, 1.0f), h, s, v);
        // grays carry no hue and black no saturation: keep the cursors where they were
        setHsv(s > 0.0f ? h : hue, v > 0.0f ? s : sat, v, emit);
    }

    // "#RRGGBB" (the "#" is optional); anything else is ignored
    bool setHex(const std::string& text, bool emit) {
        std::string hx = (!text.empty() && text[0] == '#') ? text.substr(1) : text;
        if (hx.size() != 6 || hx.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
            pd_error(this, "gr.colorpicker: invalid hex color '%s'", text.c_str());
            return false;
        }
        gramsci::Color c = gramsci::Color::fromHex(hx);
        setRgb01(c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, emit);
        return true;
    }

    // Color given as "#RRGGBB" or r g b (used by "set")
    void setColorAtoms(int argc, t_atom* argv, bool emit) {
        if (argc >= 3) {
            setRgb(atom_getfloat(&argv[0]), atom_getfloat(&argv[1]), atom_getfloat(&argv[2]), emit);
        } else if (argc >= 1 && argv[0].a_type == A_SYMBOL) {
            setHex(argv[0].a_w.w_symbol->s_name, emit);
        }
    }

    std::string getHexCode() const {
        gramsci::Color c = gramsci::Color::fromHSB(hue, sat, val);
        char buf[10];
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", c.r, c.g, c.b);
        return std::string(buf);
    }

    void output() {
        gramsci::Color c = gramsci::Color::fromHSB(hue, sat, val);

        // Outlet 2: HSV list
        t_atom hsv_atoms[3];
        SETFLOAT(&hsv_atoms[0], hue);
        SETFLOAT(&hsv_atoms[1], sat);
        SETFLOAT(&hsv_atoms[2], val);
        outletList(2, 3, hsv_atoms);

        // Outlet 1: Hex symbol
        outletSymbol(1, gensym(getHexCode().c_str()));

        // Outlet 0: RGB list
        t_atom rgb_atoms[3];
        if (normalized) {
            SETFLOAT(&rgb_atoms[0], static_cast<float>(c.r) / 255.0f);
            SETFLOAT(&rgb_atoms[1], static_cast<float>(c.g) / 255.0f);
            SETFLOAT(&rgb_atoms[2], static_cast<float>(c.b) / 255.0f);
        } else {
            SETFLOAT(&rgb_atoms[0], static_cast<float>(c.r));
            SETFLOAT(&rgb_atoms[1], static_cast<float>(c.g));
            SETFLOAT(&rgb_atoms[2], static_cast<float>(c.b));
        }
        outletList(0, 3, rgb_atoms);
    }

    void getLayout(float& sv_x, float& sv_y, float& sv_w, float& sv_h,
                   float& h_x, float& h_y, float& h_w, float& h_h,
                   float& prev_x, float& prev_y, float& prev_w, float& prev_h) const {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());
        float pad = 4.0f;
        float bot_h = 22.0f;

        float main_h = h - bot_h - pad * 3.0f;
        h_w = 18.0f;
        sv_w = std::max(20.0f, w - h_w - pad * 3.0f);
        sv_h = main_h;

        sv_x = pad;
        sv_y = pad;

        h_x = sv_x + sv_w + pad;
        h_y = pad;
        h_h = main_h;

        prev_x = pad;
        prev_y = pad + main_h + pad;
        prev_w = w - pad * 2.0f;
        prev_h = bot_h;
    }

    void mousePressed(float x, float y, int /*btn*/, int /*mods*/) {
        float sv_x, sv_y, sv_w, sv_h, h_x, h_y, h_w, h_h, px, py, pw, ph;
        getLayout(sv_x, sv_y, sv_w, sv_h, h_x, h_y, h_w, h_h, px, py, pw, ph);

        if (x >= sv_x && x <= sv_x + sv_w && y >= sv_y && y <= sv_y + sv_h) {
            drag_target = DragTarget::SvBox;
            sat = std::clamp((x - sv_x) / sv_w, 0.0f, 1.0f);
            val = std::clamp(1.0f - (y - sv_y) / sv_h, 0.0f, 1.0f);
            repaint(gramsci::LAYER_MAIN);
            output();
        } else if (x >= h_x && x <= h_x + h_w && y >= h_y && y <= h_y + h_h) {
            drag_target = DragTarget::HueBar;
            hue = std::clamp((y - h_y) / h_h, 0.0f, 1.0f);
            repaint(gramsci::LAYER_MAIN);
            output();
        }
    }

    void mouseDragged(float x, float y, float /*dx*/, float /*dy*/, int /*mods*/) {
        float sv_x, sv_y, sv_w, sv_h, h_x, h_y, h_w, h_h, px, py, pw, ph;
        getLayout(sv_x, sv_y, sv_w, sv_h, h_x, h_y, h_w, h_h, px, py, pw, ph);

        if (drag_target == DragTarget::SvBox) {
            sat = std::clamp((x - sv_x) / sv_w, 0.0f, 1.0f);
            val = std::clamp(1.0f - (y - sv_y) / sv_h, 0.0f, 1.0f);
            repaint(gramsci::LAYER_MAIN);
            output();
        } else if (drag_target == DragTarget::HueBar) {
            hue = std::clamp((y - h_y) / h_h, 0.0f, 1.0f);
            repaint(gramsci::LAYER_MAIN);
            output();
        }
    }

    void mouseReleased(float /*x*/, float /*y*/, int /*mods*/) {
        drag_target = DragTarget::None;
    }

    // Smooth gradients. Our own raster surface (Pd Vanilla) takes one color per pixel; PlugData has no image
    // command, so there the plane is built from 1 px strips: opaque hue/saturation columns shaded by
    // translucent black rows, which gives the same HSV values.
    void drawPlane(gramsci::Graphics& g, float x, float y, float w, float h) {
        const int x0 = static_cast<int>(std::round(x)), y0 = static_cast<int>(std::round(y));
        const int wi = std::max(2, static_cast<int>(std::round(w))), hi = std::max(2, static_cast<int>(std::round(h)));
        const float dx = 1.0f / static_cast<float>(wi - 1), dy = 1.0f / static_cast<float>(hi - 1);
        if (g.isRaster()) {
            std::vector<uint8_t> px(static_cast<size_t>(wi) * static_cast<size_t>(hi) * 4u);
            uint8_t* d = px.data();
            for (int j = 0; j < hi; ++j) {
                for (int i = 0; i < wi; ++i, d += 4) {
                    const gramsci::Color c = gramsci::Color::fromHSB(hue, i * dx, 1.0f - j * dy);
                    d[0] = c.r; d[1] = c.g; d[2] = c.b; d[3] = 255;
                }
            }
            g.blitRGBA(px.data(), wi, hi, static_cast<float>(x0), static_cast<float>(y0));
            return;
        }
        for (int i = 0; i < wi; ++i) {
            g.setColor(gramsci::Color::fromHSB(hue, i * dx, 1.0f));
            g.fillRect(static_cast<float>(x0 + i), static_cast<float>(y0),
                       i + 1 < wi ? 1.5f : 1.0f, static_cast<float>(hi));   // overlap hides seams
        }
        for (int j = 1; j < hi; ++j) {
            g.setColor(gramsci::Color(0, 0, 0, static_cast<uint8_t>(j * dy * 255.0f + 0.5f)));
            g.fillRect(static_cast<float>(x0), static_cast<float>(y0 + j), static_cast<float>(wi), 1.0f);
        }
    }

    void drawHueBar(gramsci::Graphics& g, float x, float y, float w, float h) {
        const int x0 = static_cast<int>(std::round(x)), y0 = static_cast<int>(std::round(y));
        const int hi = std::max(2, static_cast<int>(std::round(h)));
        const float dy = 1.0f / static_cast<float>(hi - 1);
        for (int j = 0; j < hi; ++j) {
            g.setColor(gramsci::Color::fromHSB(j * dy, 1.0f, 1.0f));
            g.fillRect(static_cast<float>(x0), static_cast<float>(y0 + j), w,
                       !g.isRaster() && j + 1 < hi ? 1.5f : 1.0f);
        }
    }

    void draw(gramsci::Graphics& g) {
        float sv_x, sv_y, sv_w, sv_h, h_x, h_y, h_w, h_h, px, py, pw, ph;
        getLayout(sv_x, sv_y, sv_w, sv_h, h_x, h_y, h_w, h_h, px, py, pw, ph);

        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, static_cast<float>(width()), static_cast<float>(height()), 4.0f);
        if (!themeName().empty()) {     // a themed panel gets an outline
            g.setColor(c_frame);
            g.strokeRoundedRect(0.5f, 0.5f, static_cast<float>(width()) - 1.0f, static_cast<float>(height()) - 1.0f, 4.0f, 1.0f);
        }

        // 1. Draw 2D Saturation-Value box
        drawPlane(g, sv_x, sv_y, sv_w, sv_h);
        g.setColor(c_frame);
        g.strokeRect(sv_x, sv_y, sv_w, sv_h, 1.0f);

        // SV Target Indicator Ring
        float target_x = sv_x + sat * sv_w;
        float target_y = sv_y + (1.0f - val) * sv_h;
        g.setColor(gramsci::Color(0, 0, 0, 200));
        g.strokeEllipse(target_x - 4.5f, target_y - 4.5f, 9.0f, 9.0f, 2.0f);
        g.setColor(gramsci::Color(255, 255, 255, 255));
        g.strokeEllipse(target_x - 3.5f, target_y - 3.5f, 7.0f, 7.0f, 1.2f);

        // 2. Draw 1D Hue Spectrum Slider
        drawHueBar(g, h_x, h_y, h_w, h_h);
        g.setColor(c_frame);
        g.strokeRect(h_x, h_y, h_w, h_h, 1.0f);

        // Hue Cursor Indicator
        float cursor_y = h_y + hue * h_h;
        g.setColor(gramsci::Color(255, 255, 255, 240));
        g.strokeRoundedRect(h_x - 1.0f, cursor_y - 2.5f, h_w + 2.0f, 5.0f, 1.5f, 1.5f);
        g.setColor(gramsci::Color(0, 0, 0, 180));
        g.strokeRoundedRect(h_x - 2.0f, cursor_y - 3.5f, h_w + 4.0f, 7.0f, 2.0f, 1.0f);

        // 3. Draw Preview Swatch and Hex Readout
        gramsci::Color cur_col = gramsci::Color::fromHSB(hue, sat, val);
        float swatch_w = 28.0f;
        g.setColor(cur_col);
        g.fillRoundedRect(px, py, swatch_w, ph, 3.0f);
        g.setColor(c_swatch_frame);
        g.strokeRoundedRect(px, py, swatch_w, ph, 3.0f, 1.0f);

        // Hex text label
        std::string hex_str = getHexCode();
        g.setColor(c_text);
        float fs = 8.5f;
        drawTextCY(g, hex_str, px + swatch_w + 8.0f, py + ph * 0.5f, pw - swatch_w - 10.0f, fs);
    }

    void onBang(int) {
        output();
    }

    void onFloat(int, float f) {
        setHsv(f, sat, val, true);
    }

    void onList(int, int argc, t_atom* argv) {
        if (argc >= 3) setColorAtoms(argc, argv, true);
    }

    void onSymbol(int, t_symbol* s) {
        if (s) setHex(s->s_name, true);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        std::string sel = s->s_name ? s->s_name : "";

        if (sel == "hsv" && argc >= 3) {
            setHsv(atom_getfloat(&argv[0]), atom_getfloat(&argv[1]), atom_getfloat(&argv[2]), true);
        } else if (sel == "rgb" && argc >= 3) {
            setColorAtoms(argc, argv, true);
        } else if (sel == "hex" && argc > 0 && argv[0].a_type == A_SYMBOL) {
            setHex(argv[0].a_w.w_symbol->s_name, true);
        } else if (argc > 0) {
            setParam(sel, argc, argv);
        }
    }

    // Shared by messages and the properties panel
    void setParam(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "set") setColorAtoms(argc, argv, false);
        else if (sel == "norm") normalized = (atom_getfloat(&argv[0]) != 0.0f);
        else if (sel == "dark") { setTheme(atom_getfloat(&argv[0]) != 0.0f); clearThemeName(); }
        else if (sel == "bgcolor") c_bg = gramsci::Color::fromParam(argc, argv, c_bg);
        else if (sel == "textcolor") c_text = gramsci::Color::fromParam(argc, argv, c_text);
        else return;
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) { w.msg("hsv", {hue, sat, val}); }
    void restoreState(const char* s, int argc, t_atom* argv) {
        if (std::string(s) == "hsv" && argc >= 3)
            setHsv(atom_getfloat(&argv[0]), atom_getfloat(&argv[1]), atom_getfloat(&argv[2]), false);
    }
    bool savesProperty(const std::string& m) const { return m != "set"; }
    void presetOutput() { output(); }

    std::string propertyArgName(const std::string& m) const {
        return m == "set" ? "" : m;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addColor("Color", "set", getHexCode().c_str());
        b.addBool("RGB output 0..1", "norm", normalized);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || argc < 1) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }
};

extern "C" void setup_gr0x2ecolorpicker(void) {
    PxColorpicker::registerClass("gr.colorpicker");
}
