/**
 * @file seq.cpp
 * @brief Modern step sequencer grid with playback cursor for Pure Data and PlugData
 *
 * Supports:
 *  - Configurable grid of tracks/rows and steps/columns (@rows N, @steps N, default 8x16)
 *  - Real-time animated vertical playback cursor
 *  - Beat grouping markers (every 4 steps)
 *  - Mouse click and drag to paint / toggle triggers
 *  - Pattern editing: set, clear, random
 *  - Dual output: active row indices (list) and current step index (float)
 *  - Resizable with responsive pad geometry
 *  - Themes (gr_theme.h): @theme and [theme name(
 */

#include "gramsci.hpp"
#include <vector>
#include <string>
#include <algorithm>
#include <random>

class PxSeq : public gramsci::Object<PxSeq> {
public:
    int num_rows = 8;
    int num_steps = 16;
    int current_step = -1; // -1 = stopped/idle

    // grid[row][step] (row 0 = top)
    std::vector<std::vector<uint8_t>> grid;

    int drag_paint_val = 1; // 1 = activate, 0 = deactivate during drag
    bool dark = true;
    std::mt19937 rng{std::random_device{}()};

    gramsci::Color c_pad_off;
    gramsci::Color c_pad_on;
    gramsci::Color c_pad_border;
    gramsci::Color c_cursor;
    gramsci::Color c_beat_marker;
    gramsci::Color c_bg;        // behind the pads
    gramsci::Color c_flash;     // mixed into the active pads under the cursor

    void onTheme(const gramsci::theme::Theme& t) {
        dark          = t.dark();
        c_bg          = t.surface;
        c_pad_off     = t.well;
        c_pad_on      = t.accent;
        c_pad_border  = t.border;
        // the cursor has to stand out from the active pads: some themes use the accent as the play color
        const bool same = t.play.r == t.accent.r && t.play.g == t.accent.g && t.play.b == t.accent.b;
        c_cursor      = same ? t.text : t.play;
        c_beat_marker = t.text.withAlpha(0.12f);
        c_flash       = t.dark() ? t.text : t.surface;      // always lightens the pad
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_pad_off     = Color::fromHSB(0.0f, 0.0f, dark ? 0.18f : 0.88f);
        c_pad_on      = Color::fromHSB(0.58f, dark ? 0.70f : 0.75f, dark ? 0.90f : 0.65f);
        c_pad_border  = Color::fromHSB(0.0f, 0.0f, dark ? 0.28f : 0.75f);
        c_cursor      = Color::fromHSB(dark ? 0.12f : 0.08f, 0.85f, dark ? 0.95f : 0.90f); // warm amber
        c_beat_marker = dark ? Color(255, 255, 255, 25) : Color(0, 0, 0, 20);
        c_bg          = Color(0, 0, 0, 60);
        c_flash       = Color(255, 255, 255, 255);
    }

    // Changes the grid size keeping the cells that still fit
    void resizeGrid(int rows, int steps) {
        num_rows = std::clamp(rows, 1, 64);
        num_steps = std::clamp(steps, 1, 128);
        grid.resize(static_cast<size_t>(num_rows));
        for (auto& r : grid) r.resize(static_cast<size_t>(num_steps), 0);
        if (current_step >= num_steps) current_step = -1;
    }

    void setup(const gramsci::ArgParser& parser) {
        num_rows = std::clamp(static_cast<int>(parser.getFloat("rows r", 8.0f)), 1, 64);
        num_steps = std::clamp(static_cast<int>(parser.getFloat("steps s", 16.0f)), 1, 128);

        initGrid();

        float defW = std::max(180.0f, static_cast<float>(num_steps) * 16.0f + 16.0f);
        float defH = std::max(100.0f, static_cast<float>(num_rows) * 14.0f + 16.0f);
        float w = parser.getFloat("width w", defW);
        float h = parser.getFloat("height h", defH);
        setSize(w, h);
        setResizable(true, 80, 50, false);

        setTheme(parser.getBool("dark", true));
        useTheme(parser);
        c_pad_off     = colorArg(parser, "padoff bg", c_pad_off);
        c_pad_on      = colorArg(parser, "accent padon", c_pad_on);
        c_pad_border  = colorArg(parser, "border", c_pad_border);
        c_cursor      = colorArg(parser, "cursor", c_cursor);
        const uint8_t beat_alpha = c_beat_marker.a;     // the beat shading stays translucent
        c_beat_marker = colorArg(parser, "beat", c_beat_marker);
        c_beat_marker.a = beat_alpha;

        createInlets(1);
        createOutlets(3); // 0: list of active row indices, 1: current step float, 2: list of all row states (0/1)
    }

    void initGrid() {
        grid.assign(static_cast<size_t>(num_rows), std::vector<uint8_t>(static_cast<size_t>(num_steps), 0));
    }

    void onResized(int, int) {
        repaint(gramsci::LAYER_MAIN);
    }

    void stepTo(int step, bool emit) {
        if (num_steps <= 0) return;
        current_step = ((step % num_steps) + num_steps) % num_steps;
        repaint(gramsci::LAYER_MAIN);

        if (emit) {
            // Outlet 2: column state list (0/1 for all rows)
            std::vector<t_atom> col_atoms(static_cast<size_t>(num_rows));
            std::vector<t_atom> active_rows;
            for (int r = 0; r < num_rows; ++r) {
                uint8_t val = grid[static_cast<size_t>(r)][static_cast<size_t>(current_step)];
                SETFLOAT(&col_atoms[static_cast<size_t>(r)], static_cast<float>(val));
                if (val > 0) {
                    t_atom a;
                    SETFLOAT(&a, static_cast<float>(r));
                    active_rows.push_back(a);
                }
            }
            outletList(2, num_rows, col_atoms.data());

            // Outlet 1: step float
            outletFloat(1, static_cast<float>(current_step));

            // Outlet 0: active row indices list
            if (!active_rows.empty()) {
                outletList(0, static_cast<int>(active_rows.size()), active_rows.data());
            }
        }
    }

    void getPadMetrics(float& pad_x, float& pad_y, float& pad_w, float& pad_h, float& gap_x, float& gap_y) const {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());
        float margin = 4.0f;
        gap_x = 2.0f;
        gap_y = 2.0f;

        float total_w = w - margin * 2.0f - gap_x * static_cast<float>(num_steps - 1);
        float total_h = h - margin * 2.0f - gap_y * static_cast<float>(num_rows - 1);

        pad_w = std::max(2.0f, total_w / static_cast<float>(num_steps));
        pad_h = std::max(2.0f, total_h / static_cast<float>(num_rows));
        pad_x = margin;
        pad_y = margin;
    }

    bool getCellAt(float x, float y, int& out_r, int& out_s) const {
        float px, py, pw, ph, gx, gy;
        getPadMetrics(px, py, pw, ph, gx, gy);

        float rel_x = x - px;
        float rel_y = y - py;
        if (rel_x < 0.0f || rel_y < 0.0f) return false;

        int s = static_cast<int>(rel_x / (pw + gx));
        int r = static_cast<int>(rel_y / (ph + gy));

        if (r >= 0 && r < num_rows && s >= 0 && s < num_steps) {
            out_r = r;
            out_s = s;
            return true;
        }
        return false;
    }

    void mousePressed(float x, float y, int /*btn*/, int /*mods*/) {
        int r, s;
        if (getCellAt(x, y, r, s)) {
            drag_paint_val = (grid[static_cast<size_t>(r)][static_cast<size_t>(s)] == 0) ? 1 : 0;
            grid[static_cast<size_t>(r)][static_cast<size_t>(s)] = static_cast<uint8_t>(drag_paint_val);
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void mouseDragged(float x, float y, float /*dx*/, float /*dy*/, int /*mods*/) {
        int r, s;
        if (getCellAt(x, y, r, s)) {
            if (grid[static_cast<size_t>(r)][static_cast<size_t>(s)] != drag_paint_val) {
                grid[static_cast<size_t>(r)][static_cast<size_t>(s)] = static_cast<uint8_t>(drag_paint_val);
                repaint(gramsci::LAYER_MAIN);
            }
        }
    }

    void draw(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        float px, py, pw, ph, gx, gy;
        getPadMetrics(px, py, pw, ph, gx, gy);

        // Container background
        g.setColor(c_bg);
        g.fillRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 4.0f);

        float r_corner = std::min(2.5f, std::min(pw, ph) * 0.35f);

        // 1. Draw Step Pads
        for (int s = 0; s < num_steps; ++s) {
            float x = px + static_cast<float>(s) * (pw + gx);
            bool is_cursor_step = (s == current_step);
            bool is_beat_start = (s % 4 == 0);

            // Beat group tint
            if (is_beat_start) {
                g.setColor(c_beat_marker);
                g.fillRect(x - gx * 0.5f, py - 1.0f, pw + gx, h - py * 2.0f + 2.0f);
            }

            for (int r = 0; r < num_rows; ++r) {
                float y = py + static_cast<float>(r) * (ph + gy);
                bool active = (grid[static_cast<size_t>(r)][static_cast<size_t>(s)] > 0);

                if (active) {
                    g.setColor(is_cursor_step ? gramsci::Color::lerp(c_pad_on, c_flash, 0.3f) : c_pad_on);
                    g.fillRoundedRect(x, y, pw, ph, r_corner);
                } else {
                    g.setColor(is_cursor_step ? gramsci::Color::lerp(c_pad_off, c_cursor, 0.25f) : c_pad_off);
                    g.fillRoundedRect(x, y, pw, ph, r_corner);
                }

                // Pad border
                g.setColor(active ? c_pad_on : c_pad_border);
                g.strokeRoundedRect(x, y, pw, ph, r_corner, 1.0f);
            }

            // 2. Playhead cursor top marker & column glow
            if (is_cursor_step) {
                g.setColor(c_cursor);
                g.fillRect(x, 1.0f, pw, 2.5f);
                g.setColor(gramsci::Color(c_cursor.r, c_cursor.g, c_cursor.b, 35));
                g.fillRoundedRect(x - 0.5f, py - 1.0f, pw + 1.0f, h - py * 2.0f + 2.0f, r_corner);
            }
        }
    }

    void onBang(int) {
        stepTo(current_step + 1, true);
    }

    void onFloat(int, float f) {
        stepTo(static_cast<int>(f), true);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;

        if (sel == "reset") {
            current_step = -1;
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "step" && argc > 0) {
            stepTo(static_cast<int>(atom_getfloat(&argv[0])), true);
        } else if (sel == "clear") {
            initGrid();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "random") {
            const float density = argc > 0 ? std::clamp(atom_getfloat(&argv[0]), 0.0f, 1.0f) : 0.25f;
            std::bernoulli_distribution on(density);
            for (auto& row : grid)
                for (auto& cell : row) cell = on(rng) ? 1 : 0;
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "set" && argc >= 3) {
            int r = static_cast<int>(atom_getfloat(&argv[0]));
            int st = static_cast<int>(atom_getfloat(&argv[1]));
            int v = static_cast<int>(atom_getfloat(&argv[2]));
            if (r >= 0 && r < num_rows && st >= 0 && st < num_steps) {
                grid[static_cast<size_t>(r)][static_cast<size_t>(st)] = (v > 0) ? 1 : 0;
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "rows") resizeGrid(static_cast<int>(v), num_steps);
        else if (sel == "steps") resizeGrid(num_rows, static_cast<int>(v));
        else if (sel == "dark") { setTheme(v != 0.0f); clearThemeName(); }
        else if (sel == "accent") c_pad_on = Color::fromParam(argc, argv, c_pad_on);
        else if (sel == "padoff") c_pad_off = Color::fromParam(argc, argv, c_pad_off);
        else if (sel == "border") c_pad_border = Color::fromParam(argc, argv, c_pad_border);
        else if (sel == "cursor") c_cursor = Color::fromParam(argc, argv, c_cursor);
        else if (sel == "beat") {
            const uint8_t alpha = c_beat_marker.a;      // the beat shading stays translucent
            c_beat_marker = Color::fromParam(argc, argv, c_beat_marker);
            c_beat_marker.a = alpha;
        } else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        for (size_t r = 0; r < grid.size(); ++r) {
            Atoms a{static_cast<float>(r)};
            for (const auto cell : grid[r]) a.f(static_cast<float>(cell));
            w.msg("cells", a);
        }
    }
    void restoreState(const char* s, int argc, t_atom* argv) {
        if (std::string(s) != "cells" || argc < 1) return;
        const int r = static_cast<int>(atom_getfloat(&argv[0]));
        if (r < 0 || r >= static_cast<int>(grid.size())) return;
        auto& row = grid[static_cast<size_t>(r)];
        for (size_t c = 0; c < row.size() && static_cast<int>(c) + 1 < argc; ++c)
            row[c] = atom_getfloat(&argv[c + 1]) > 0.0f ? 1 : 0;
    }
    // no presetOutput(): the pattern goes out when the sequencer steps

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addInt("Rows (tracks)", "rows", num_rows, 1, 64);
        b.addInt("Steps", "steps", num_steps, 1, 128);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Active pad", "accent", c_pad_on.toHex().c_str());
        b.addColor("Empty pad", "padoff", c_pad_off.toHex().c_str());
        b.addColor("Pad border", "border", c_pad_border.toHex().c_str());
        b.addColor("Cursor", "cursor", c_cursor.toHex().c_str());
        b.addColor("Beat shading", "beat", c_beat_marker.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2eseq(void) {
    PxSeq::registerClass("gr.seq");
}
