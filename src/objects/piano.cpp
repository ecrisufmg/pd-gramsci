/**
 * @file piano.cpp
 * @brief Modern interactive musical keyboard for Pure Data and PlugData
 *
 * Supports:
 *  - Responsive multi-octave musical piano keyboard
 *  - Polyphonic visual illumination of active keys
 *  - Interactive mouse playing with vertical velocity sensitivity
 *  - Glissando by dragging across keys
 *  - Middle C (MIDI 60) visual marker
 *  - MIDI note on/off input (lists or floats) and dual outlet output (pitch, velocity)
 *  - Resizable with proportional key geometry
 *  - Themes (gr_theme.h): @theme and [theme name(; the white keys stay light and the black ones dark
 */

#include "gramsci.hpp"
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>

class PxPiano : public gramsci::Object<PxPiano> {
public:
    int low_key = 48; // C3
    int num_octaves = 2;
    int high_key = 72; // C5 (inclusive)

    int active_mouse_key = -1;
    bool vel_sensitive = true;
    int default_velocity = 100;

    std::vector<int> key_velocities; // size 128

    gramsci::Color c_white_key;
    gramsci::Color c_white_active;
    gramsci::Color c_black_key;
    gramsci::Color c_black_active;
    gramsci::Color c_border;
    gramsci::Color c_dot, c_dot_active;     // middle C marker
    bool dark = true;
    bool inverted = false;

    static constexpr int MAX_LOW = 115; // G8: leaves at least one octave below 127
    static constexpr int MAX_OCTAVES = 10;

    static bool isBlack(int midi) {
        int m = midi % 12;
        return (m == 1 || m == 3 || m == 6 || m == 8 || m == 10);
    }

    // The keyboard always starts and ends on a white key
    void setRange(int low, int octaves) {
        low_key = std::clamp(low, 0, MAX_LOW);
        if (isBlack(low_key)) low_key--;
        num_octaves = std::clamp(octaves, 1, MAX_OCTAVES);
        high_key = std::min(low_key + num_octaves * 12, 127);
    }

    static float luma(const gramsci::Color& c) { return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b; }

    static bool alike(const gramsci::Color& a, const gramsci::Color& b) {
        const int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
        return dr * dr + dg * dg + db * db < 90 * 90;
    }

    // The theme's surface and text colors form the natural and accidental keys (kept distinct if needed),
    // and inverted mode swaps them for a harpsichord-style keyboard.
    void onTheme(const gramsci::theme::Theme& t) {
        using gramsci::Color;
        const Color white(255, 255, 255), black(0, 0, 0);
        dark = t.dark();
        Color nat = dark ? Color::lerp(t.text, t.surface, 0.08f) : t.surface;
        Color acc = dark ? t.surface : t.text;
        if (std::fabs(luma(nat) - luma(acc)) < 60.0f) {
            if (luma(nat) < 160.0f) nat = Color::lerp(nat, white, 0.45f);
            if (luma(acc) > 95.0f) acc = Color::lerp(acc, black, 0.45f);
        }
        c_white_key = inverted ? acc : nat;
        c_black_key = inverted ? nat : acc;
        const Color middle = Color::lerp(c_white_key, c_black_key, 0.45f);
        // the border separates neighboring white keys
        c_border = std::fabs(luma(t.border) - luma(c_white_key)) < 35.0f ? middle : t.border;
        c_white_active = alike(t.accent, c_white_key) ? middle : t.accent;
        c_black_active = alike(t.accent, c_black_key) ? middle : t.accent;
        c_dot = middle;
        c_dot_active = t.onAccent;
    }

    void setTheme(bool isDark) {
        dark = isDark;
        c_white_key    = gramsci::Color::fromHSB(0.0f, 0.0f, dark ? 0.94f : 0.98f);
        c_black_key    = gramsci::Color::fromHSB(0.0f, 0.0f, dark ? 0.16f : 0.20f);
        c_border       = gramsci::Color::fromHSB(0.0f, 0.0f, dark ? 0.25f : 0.70f);
        c_white_active = gramsci::Color::fromHSB(0.58f, dark ? 0.65f : 0.70f, dark ? 0.88f : 0.60f);
        c_black_active = gramsci::Color::fromHSB(0.58f, 0.85f, dark ? 0.95f : 0.75f);
        if (inverted) {
            std::swap(c_white_key, c_black_key);
            std::swap(c_white_active, c_black_active);
        }
        c_dot          = gramsci::Color(100, 100, 100, 140);
        c_dot_active   = gramsci::Color(255, 255, 255, 220);
    }

    void setup(const gramsci::ArgParser& parser) {
        setRange(static_cast<int>(parser.getFloat("low first", 48.0f)),
                 static_cast<int>(parser.getFloat("octaves oct", 2.0f)));

        vel_sensitive = parser.getBool("velocity velsens", true);
        default_velocity = std::clamp(static_cast<int>(parser.getFloat("defvel vel", 100.0f)), 1, 127);

        key_velocities.assign(128, 0);

        int n_white = countWhiteKeys(low_key, high_key);
        float defW = std::max(160.0f, static_cast<float>(n_white) * 16.0f);
        float defH = 64.0f;
        float w = parser.getFloat("width w", defW);
        float h = parser.getFloat("height h", defH);
        setSize(w, h);
        setResizable(true, 80, 30, false);

        inverted = parser.getBool("invert inverted", false);
        setTheme(parser.getBool("dark", true));
        useTheme(parser);
        c_white_key = colorArg(parser, "whitekey", c_white_key);
        c_black_key = colorArg(parser, "blackkey", c_black_key);
        c_border    = colorArg(parser, "border", c_border);
        // @accent colors every pressed key; @blackactive overrides the black ones
        if (parser.has("accent")) c_white_active = c_black_active = colorArg(parser, "accent", c_white_active);
        c_black_active = colorArg(parser, "blackactive", c_black_active);

        createInlets(1);
        createOutlets(2); // outlet 0: pitch, outlet 1: velocity
    }

    static int countWhiteKeys(int low, int high) {
        int count = 0;
        for (int k = low; k <= high; ++k) {
            if (!isBlack(k)) count++;
        }
        return count;
    }

    void onResized(int, int) {
        repaint(gramsci::LAYER_MAIN);
    }

    int getKeyAt(float x, float y, int& out_vel) const {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());
        if (x < 0.0f || x >= w || y < 0.0f || y >= h) return -1;

        int n_white = countWhiteKeys(low_key, high_key);
        if (n_white <= 0) return -1;
        float white_w = w / static_cast<float>(n_white);
        float black_w = white_w * 0.62f;
        float black_h = h * 0.62f;

        // 1. Check black keys first (they sit on top)
        if (y < black_h) {
            int w_idx = 0;
            for (int k = low_key; k <= high_key; ++k) {
                if (isBlack(k)) {
                    float bx = static_cast<float>(w_idx) * white_w - black_w * 0.5f;
                    if (x >= bx && x < bx + black_w) {
                        out_vel = vel_sensitive ? std::clamp(static_cast<int>(35.0f + (y / black_h) * 92.0f), 1, 127) : default_velocity;
                        return k;
                    }
                } else {
                    w_idx++;
                }
            }
        }

        // 2. Check white keys
        int w_idx = static_cast<int>(x / white_w);
        int cur_w = 0;
        for (int k = low_key; k <= high_key; ++k) {
            if (!isBlack(k)) {
                if (cur_w == w_idx) {
                    out_vel = vel_sensitive ? std::clamp(static_cast<int>(30.0f + (y / h) * 97.0f), 1, 127) : default_velocity;
                    return k;
                }
                cur_w++;
            }
        }
        return -1;
    }

    void noteOn(int note, int vel, bool emit) {
        if (note < 0 || note >= 128) return;
        key_velocities[static_cast<size_t>(note)] = vel;
        repaint(gramsci::LAYER_MAIN);
        if (emit) {
            outletFloat(1, static_cast<float>(vel));
            outletFloat(0, static_cast<float>(note));
        }
    }

    void noteOff(int note, bool emit) {
        if (note < 0 || note >= 128) return;
        key_velocities[static_cast<size_t>(note)] = 0;
        repaint(gramsci::LAYER_MAIN);
        if (emit) {
            outletFloat(1, 0.0f);
            outletFloat(0, static_cast<float>(note));
        }
    }

    void mousePressed(float x, float y, int /*btn*/, int /*mods*/) {
        int vel = default_velocity;
        int k = getKeyAt(x, y, vel);
        if (k >= 0) {
            active_mouse_key = k;
            noteOn(k, vel, true);
        }
    }

    void mouseDragged(float x, float y, float /*dx*/, float /*dy*/, int /*mods*/) {
        int vel = default_velocity;
        int k = getKeyAt(x, y, vel);
        if (k != active_mouse_key) {
            if (active_mouse_key >= 0) {
                noteOff(active_mouse_key, true);
            }
            if (k >= 0) {
                active_mouse_key = k;
                noteOn(k, vel, true);
            } else {
                active_mouse_key = -1;
            }
        }
    }

    void mouseReleased(float /*x*/, float /*y*/, int /*mods*/) {
        if (active_mouse_key >= 0) {
            noteOff(active_mouse_key, true);
            active_mouse_key = -1;
        }
    }

    void draw(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        int n_white = countWhiteKeys(low_key, high_key);
        if (n_white <= 0) return;

        float white_w = w / static_cast<float>(n_white);
        float black_w = std::max(6.0f, white_w * 0.62f);
        float black_h = h * 0.62f;

        // 1. Draw White Keys
        int w_idx = 0;
        for (int k = low_key; k <= high_key; ++k) {
            if (!isBlack(k)) {
                float kx = static_cast<float>(w_idx) * white_w;
                bool is_active = (key_velocities[static_cast<size_t>(k)] > 0);

                g.setColor(is_active ? c_white_active : c_white_key);
                g.fillRoundedRect(kx + 0.5f, 0.5f, white_w - 1.0f, h - 1.0f, 2.0f);

                g.setColor(c_border);
                g.strokeRoundedRect(kx + 0.5f, 0.5f, white_w - 1.0f, h - 1.0f, 2.0f, 1.0f);

                // Middle C dot marker
                if (k == 60) {
                    g.setColor(is_active ? c_dot_active : c_dot);
                    g.fillEllipse(kx + white_w * 0.5f - 2.0f, h - 8.0f, 4.0f, 4.0f);
                }

                w_idx++;
            }
        }

        // 2. Draw Black Keys
        w_idx = 0;
        for (int k = low_key; k <= high_key; ++k) {
            if (isBlack(k)) {
                float bx = static_cast<float>(w_idx) * white_w - black_w * 0.5f;
                bool is_active = (key_velocities[static_cast<size_t>(k)] > 0);

                // Black key drop shadow
                g.setColor(gramsci::Color(0, 0, 0, 60));
                g.fillRoundedRect(bx, 0.0f, black_w, black_h + 1.5f, 2.0f);

                // Black key body
                g.setColor(is_active ? c_black_active : c_black_key);
                g.fillRoundedRect(bx + 0.5f, 0.5f, black_w - 1.0f, black_h - 1.0f, 2.0f);

                // Subtle outline
                g.setColor(is_active ? c_black_active : gramsci::Color(0, 0, 0, 120));
                g.strokeRoundedRect(bx + 0.5f, 0.5f, black_w - 1.0f, black_h - 1.0f, 2.0f, 1.0f);
            } else {
                w_idx++;
            }
        }
    }

    void onFloat(int, float f) {
        int note = static_cast<int>(f);
        if (note > 0) {
            noteOn(note, default_velocity, false);
        } else {
            // 0 or negative clears
            for (size_t i = 0; i < key_velocities.size(); ++i) key_velocities[i] = 0;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void onList(int, int argc, t_atom* argv) {
        if (argc >= 2) {
            int note = static_cast<int>(atom_getfloat(&argv[0]));
            int vel = static_cast<int>(atom_getfloat(&argv[1]));
            if (vel > 0) {
                noteOn(note, vel, true);
            } else {
                noteOff(note, true);
            }
        } else if (argc == 1) {
            onFloat(0, atom_getfloat(&argv[0]));
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        std::string sel = s->s_name ? s->s_name : "";

        if (sel == "set" && argc >= 2) {
            int note = static_cast<int>(atom_getfloat(&argv[0]));
            int vel = static_cast<int>(atom_getfloat(&argv[1]));
            if (vel > 0) {
                noteOn(note, vel, false);
            } else {
                noteOff(note, false);
            }
        } else if (sel == "clear") {
            for (size_t i = 0; i < key_velocities.size(); ++i) key_velocities[i] = 0;
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "default") {
            clearManualColors();
            clearThemeName();
            inverted = false;
            setTheme(true);
            repaint(gramsci::LAYER_MAIN);
        } else if (argc > 0 && setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        const float f = atom_getfloat(&argv[0]);
        if (sel == "low") setRange(static_cast<int>(f), num_octaves);
        else if (sel == "octaves") setRange(low_key, static_cast<int>(f));
        else if (sel == "velocity") vel_sensitive = (f != 0.0f);
        else if (sel == "defvel") default_velocity = std::clamp(static_cast<int>(f), 1, 127);
        else if (sel == "dark") { clearManualColors(); setTheme(f != 0.0f); clearThemeName(); }
        else if (sel == "invert" || sel == "inverted") {
            const bool inv = (f != 0.0f);
            if (inv != inverted) {
                inverted = inv;
                std::swap(c_white_key, c_black_key);
                std::swap(c_white_active, c_black_active);
            }
        }
        else if (sel == "whitekey") c_white_key = gramsci::Color::fromParam(argc, argv, c_white_key);
        else if (sel == "blackkey") c_black_key = gramsci::Color::fromParam(argc, argv, c_black_key);
        else if (sel == "border") c_border = gramsci::Color::fromParam(argc, argv, c_border);
        else if (sel == "accent") c_white_active = c_black_active = gramsci::Color::fromParam(argc, argv, c_white_active);
        else if (sel == "whiteactive") c_white_active = gramsci::Color::fromParam(argc, argv, c_white_active);
        else if (sel == "blackactive") c_black_active = gramsci::Color::fromParam(argc, argv, c_black_active);
        else return false;
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addInt("Lowest note", "low", low_key, 0, MAX_LOW);
        b.addInt("Octaves", "octaves", num_octaves, 1, MAX_OCTAVES);
        b.addBool("Velocity from click", "velocity", vel_sensitive);
        b.addInt("Fixed velocity", "defvel", default_velocity, 1, 127);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addBool("Inverted (harpsichord)", "invert", inverted);
        b.addColor("White keys", "whitekey", c_white_key.toHex().c_str());
        b.addColor("Black keys", "blackkey", c_black_key.toHex().c_str());
        b.addColor("Border", "border", c_border.toHex().c_str());
        b.addColor("Pressed white", "whiteactive", c_white_active.toHex().c_str());
        b.addColor("Pressed black", "blackactive", c_black_active.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || argc < 1) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }
};

extern "C" void setup_gr0x2epiano(void) {
    PxPiano::registerClass("gr.piano");
}
