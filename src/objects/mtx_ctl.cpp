/**
 * @file mtx_ctl.cpp
 * @brief High-performance native Pure Data and PlugData matrix controller and visualizer
 *
 * Modeled after mtxgui (planifolia), featuring:
 *  - 2D grid of interactive matrix cells with rounded rectangles
 *  - Full mtxgui command protocol:
 *      * element / set <row> <col> <val>
 *      * row <rownum> [vals...] (set or get)
 *      * col <colnum> [vals...] (set or get)
 *      * matrix [rows cols vals...] (set or get)
 *      * get <row> <col>
 *      * mtxdump 0|1 (continuous matrix dump on change)
 *      * setrows, setcols, setsize, setcellsize, setnewargs
 *  - Individual cell, row, and column colors for lit and empty cells (e.g. rainbow / Wiphala grids)
 *  - Themes (gr_theme.h): @theme, [theme name(, and [; gramsci-theme name( for every matrix at once
 *  - Interactive click and drag: paint/toggle cells with immediate "changed <row> <col> <val>"
 *  - Resizable with dynamic cell metrics
 *  - Compatible with [route cell row col changed mtx]
 */

#include "gramsci.hpp"
#include <optional>
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>
#include <random>

// Colors that override the general one for a column, a row or a single cell (in that order of strength)
struct ColorOverrides {
    std::vector<std::optional<gramsci::Color>> cell, row, col;
    int rows = 0, cols = 0;

    // keeps the overrides that still fit the new size
    void resize(int r, int c) {
        std::vector<std::optional<gramsci::Color>> next(static_cast<size_t>(r) * static_cast<size_t>(c));
        for (int i = 0; i < std::min(r, rows); ++i)
            for (int j = 0; j < std::min(c, cols); ++j)
                next[static_cast<size_t>(i * c + j)] = cell[static_cast<size_t>(i * cols + j)];
        cell.swap(next);
        row.resize(static_cast<size_t>(r));
        col.resize(static_cast<size_t>(c));
        rows = r;
        cols = c;
    }

    void clear() {
        std::fill(cell.begin(), cell.end(), std::nullopt);
        std::fill(row.begin(), row.end(), std::nullopt);
        std::fill(col.begin(), col.end(), std::nullopt);
    }

    gramsci::Color get(int r, int c, const gramsci::Color& general) const {
        const auto& one = cell[static_cast<size_t>(r * cols + c)];
        if (one) return *one;
        if (row[static_cast<size_t>(r)]) return *row[static_cast<size_t>(r)];
        if (col[static_cast<size_t>(c)]) return *col[static_cast<size_t>(c)];
        return general;
    }
};

class PxMtxCtl : public gramsci::Object<PxMtxCtl> {
public:
    static constexpr bool hasLoadbang() { return true; }
    int num_rows = 3;
    int num_cols = 4;
    float cell_size = 13.0f;
    float cell_gap = 2.0f;
    float cell_radius = 2.0f;
    bool mtx_dump = false;
    bool show_bg = false;
    std::mt19937 rng{std::random_device{}()};

    // Grid values (0.0f to 1.0f or arbitrary)
    std::vector<std::vector<float>> grid;

    // Colors per cell, row and column, for lit and for empty cells
    ColorOverrides on_colors, off_colors;

    // Base colors
    gramsci::Color c_bg;
    gramsci::Color c_off;
    gramsci::Color c_on;
    gramsci::Color c_border;

    float drag_paint_val = 1.0f;

    static constexpr int kMaxSide = 256;

    // A theme sets the general colors; colors given to cells, rows and columns stay
    void onTheme(const gramsci::theme::Theme& t) {
        show_bg  = t.background || t.hasGap;
        c_bg     = t.hasGap ? t.gap : t.surface;     // between the cells
        c_off    = t.well;
        c_on     = t.accent;
        c_border = t.border;
    }

    // Three numbers above 1 are r g b in 0..255 (as in mtxgui); otherwise h s b or #RRGGBB
    static gramsci::Color readColor(int argc, const t_atom* argv, const gramsci::Color& fallback) {
        if (argc >= 3 && argv[0].a_type == A_FLOAT) {
            const float a = atom_getfloat(const_cast<t_atom*>(&argv[0])), b = atom_getfloat(const_cast<t_atom*>(&argv[1])),
                        c = atom_getfloat(const_cast<t_atom*>(&argv[2]));
            if (a > 1.0f || b > 1.0f || c > 1.0f) {
                auto u = [](float v) { return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f)); };
                return gramsci::Color(u(a), u(b), u(c));
            }
        }
        return gramsci::Color::fromParam(argc, argv, fallback);
    }

    // New number of rows and columns, keeping the values and colors that still fit
    void setDimensions(int rows, int cols) {
        rows = std::clamp(rows, 1, kMaxSide);
        cols = std::clamp(cols, 1, kMaxSide);
        if (rows == num_rows && cols == num_cols) return;
        num_rows = rows;
        num_cols = cols;
        grid.resize(static_cast<size_t>(rows));
        for (auto& line : grid) line.resize(static_cast<size_t>(cols), 0.0f);
        on_colors.resize(rows, cols);
        off_colors.resize(rows, cols);
        updateSizeFromCells();
    }

    void setup(const gramsci::ArgParser& parser) {
        // Positional syntax: [gr.mtx_ctl], [gr.mtx_ctl 4 2], [gr.mtx_ctl 2 3 20]
        if (parser.positionalCount() >= 1 && !parser.positional()[0].is_symbol) {
            num_rows = std::max(1, static_cast<int>(parser.positional()[0].f));
        } else {
            num_rows = std::max(1, static_cast<int>(parser.getFloat("rows r", 3.0f)));
        }

        if (parser.positionalCount() >= 2 && !parser.positional()[1].is_symbol) {
            num_cols = std::max(1, static_cast<int>(parser.positional()[1].f));
        } else {
            num_cols = std::max(1, static_cast<int>(parser.getFloat("cols c", 4.0f)));
        }

        if (parser.positionalCount() >= 3 && !parser.positional()[2].is_symbol) {
            cell_size = std::max(4.0f, parser.positional()[2].f);
        } else {
            cell_size = std::max(4.0f, parser.getFloat("cellsize size", 13.0f));
        }

        cell_gap = parser.getFloat("gap", 2.0f);
        cell_radius = parser.getFloat("radius rad", 2.0f);
        mtx_dump = parser.getBool("mtxdump dump", false);

        if (parser.has("dark")) setThemeByName(parser.getBool("dark", true) ? "dark" : "light");
        useTheme(parser);
        // explicit colors win over the theme
        auto attr = [&](const char* names, gramsci::Color& color) {
            const auto words = parser.getValues(names);
            if (words.empty()) return false;
            std::vector<t_atom> atoms(words.size());
            for (size_t i = 0; i < words.size(); ++i) {
                if (words[i].is_symbol) SETSYMBOL(&atoms[i], gensym(words[i].raw.c_str()));
                else SETFLOAT(&atoms[i], words[i].f);
            }
            color = readColor(static_cast<int>(atoms.size()), atoms.data(), color);
            return true;
        };
        if (attr("bg bgcolor", c_bg)) show_bg = true;
        attr("coloroffs offcolor", c_off);
        attr("colorons oncolor accent", c_on);
        attr("border", c_border);

        reinitStorage();
        updateSizeFromCells();

        createInlets(1);
        createOutlets(3); // 0: tagged messages, 1: changed [r c val], 2: mtx [rows cols vals...]
    }

    void reinitStorage() {
        grid.assign(static_cast<size_t>(num_rows), std::vector<float>(static_cast<size_t>(num_cols), 0.0f));
        on_colors.resize(num_rows, num_cols);
        off_colors.resize(num_rows, num_cols);
    }

    void updateSizeFromCells() {
        float pad = 2.0f;
        float total_w = pad * 2.0f + static_cast<float>(num_cols) * cell_size + static_cast<float>(num_cols - 1) * cell_gap;
        float total_h = pad * 2.0f + static_cast<float>(num_rows) * cell_size + static_cast<float>(num_rows - 1) * cell_gap;
        setResizable(true, 16, 16, false);
        setSize(total_w, total_h);
    }

    void onResized(int, int) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());
        float pad = 2.0f;
        float avail_w = w - pad * 2.0f - static_cast<float>(num_cols - 1) * cell_gap;
        float avail_h = h - pad * 2.0f - static_cast<float>(num_rows - 1) * cell_gap;
        float cs_x = std::max(2.0f, avail_w / static_cast<float>(num_cols));
        float cs_y = std::max(2.0f, avail_h / static_cast<float>(num_rows));
        cell_size = std::min(cs_x, cs_y);
        repaint(gramsci::LAYER_MAIN);
    }

    bool getCellAt(float x, float y, int& out_r, int& out_c) const {
        float pad = 2.0f;
        float rel_x = x - pad;
        float rel_y = y - pad;
        if (rel_x < 0.0f || rel_y < 0.0f) return false;

        float stride = cell_size + cell_gap;
        int c = static_cast<int>(rel_x / stride);
        int r = static_cast<int>(rel_y / stride);

        if (r >= 0 && r < num_rows && c >= 0 && c < num_cols) {
            float in_cell_x = rel_x - static_cast<float>(c) * stride;
            float in_cell_y = rel_y - static_cast<float>(r) * stride;
            if (in_cell_x <= cell_size && in_cell_y <= cell_size) {
                out_r = r;
                out_c = c;
                return true;
            }
        }
        return false;
    }

    void setCell(int r, int c, float val, bool emit) {
        if (r < 0 || r >= num_rows || c < 0 || c >= num_cols) return;
        if (grid[static_cast<size_t>(r)][static_cast<size_t>(c)] != val) {
            grid[static_cast<size_t>(r)][static_cast<size_t>(c)] = val;
            repaint(gramsci::LAYER_MAIN);
            if (emit) {
                emitChanged(r, c, val);
                if (mtx_dump) emitMatrix();
            }
        }
    }

    void emitChanged(int r, int c, float val) {
        // Tagged message: changed <row> <col> <val>
        t_atom atoms[4];
        SETSYMBOL(&atoms[0], gensym("changed"));
        SETFLOAT(&atoms[1], static_cast<float>(r));
        SETFLOAT(&atoms[2], static_cast<float>(c));
        SETFLOAT(&atoms[3], val);
        // right to left: raw [row col val], then the tagged message
        outletList(1, 3, &atoms[1]);
        outletAnything(0, gensym("changed"), 3, &atoms[1]);
    }

    void emitCell(float val) {
        t_atom a;
        SETFLOAT(&a, val);
        outletAnything(0, gensym("cell"), 1, &a);
    }

    void emitRow(int r) {
        if (r < 0 || r >= num_rows) return;
        std::vector<t_atom> atoms(static_cast<size_t>(num_cols));
        for (int c = 0; c < num_cols; ++c) {
            SETFLOAT(&atoms[static_cast<size_t>(c)], grid[static_cast<size_t>(r)][static_cast<size_t>(c)]);
        }
        outletAnything(0, gensym("row"), num_cols, atoms.data());
    }

    void emitCol(int c) {
        if (c < 0 || c >= num_cols) return;
        std::vector<t_atom> atoms(static_cast<size_t>(num_rows));
        for (int r = 0; r < num_rows; ++r) {
            SETFLOAT(&atoms[static_cast<size_t>(r)], grid[static_cast<size_t>(r)][static_cast<size_t>(c)]);
        }
        outletAnything(0, gensym("col"), num_rows, atoms.data());
    }

    void emitMatrix() {
        size_t total = static_cast<size_t>(2 + num_rows * num_cols);
        std::vector<t_atom> atoms(total);
        SETFLOAT(&atoms[0], static_cast<float>(num_rows));
        SETFLOAT(&atoms[1], static_cast<float>(num_cols));
        size_t idx = 2;
        for (int r = 0; r < num_rows; ++r) {
            for (int c = 0; c < num_cols; ++c) {
                SETFLOAT(&atoms[idx], grid[static_cast<size_t>(r)][static_cast<size_t>(c)]);
                idx++;
            }
        }
        outletList(2, static_cast<int>(total), atoms.data());
        outletAnything(0, gensym("mtx"), static_cast<int>(total), atoms.data());
    }

    void mousePressed(float x, float y, int /*btn*/, int /*mods*/) {
        int r, c;
        if (getCellAt(x, y, r, c)) {
            float cur = grid[static_cast<size_t>(r)][static_cast<size_t>(c)];
            drag_paint_val = (cur > 0.0f) ? 0.0f : 1.0f;
            setCell(r, c, drag_paint_val, true);
        }
    }

    void mouseDragged(float x, float y, float /*dx*/, float /*dy*/, int /*mods*/) {
        int r, c;
        if (getCellAt(x, y, r, c)) {
            setCell(r, c, drag_paint_val, true);
        }
    }

    void draw(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        // Background
        if (show_bg) {
            g.setColor(c_bg);
            g.fillRect(0, 0, w, h);
        }

        // Draw cells
        float pad = 2.0f;
        float stride = cell_size + cell_gap;

        for (int r = 0; r < num_rows; ++r) {
            float y = pad + static_cast<float>(r) * stride;
            for (int c = 0; c < num_cols; ++c) {
                float x = pad + static_cast<float>(c) * stride;
                float val = grid[static_cast<size_t>(r)][static_cast<size_t>(c)];

                // empty color, blended towards the lit color for values between 0 and 1
                gramsci::Color color = off_colors.get(r, c, c_off);
                if (val > 0.0f) {
                    const gramsci::Color lit = on_colors.get(r, c, c_on);
                    color = val < 1.0f ? gramsci::Color::lerp(color, lit, val) : lit;
                }
                g.setColor(color);
                g.fillRoundedRect(x, y, cell_size, cell_size, cell_radius);

                // Cell outline border
                g.setColor(c_border);
                g.strokeRoundedRect(x, y, cell_size, cell_size, cell_radius, 1.0f);
            }
        }
    }

    void onBang(int) {
        emitMatrix();
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        std::string sel = s->s_name ? s->s_name : "";

        if ((sel == "set" || sel == "element") && argc >= 3) {
            int r = static_cast<int>(atom_getfloat(&argv[0]));
            int c = static_cast<int>(atom_getfloat(&argv[1]));
            float val = atom_getfloat(&argv[2]);
            setCell(r, c, val, true);
        } else if ((sel == "get" || sel == "element") && argc >= 2) {
            int r = static_cast<int>(atom_getfloat(&argv[0]));
            int c = static_cast<int>(atom_getfloat(&argv[1]));
            if (r >= 0 && r < num_rows && c >= 0 && c < num_cols) {
                emitCell(grid[static_cast<size_t>(r)][static_cast<size_t>(c)]);
            }
        } else if (sel == "row" && argc >= 2) {
            int r = static_cast<int>(atom_getfloat(&argv[0]));
            if (r >= 0 && r < num_rows) {
                for (int c = 0; c < num_cols && c < argc - 1; ++c) {
                    grid[static_cast<size_t>(r)][static_cast<size_t>(c)] = atom_getfloat(&argv[c + 1]);
                }
                repaint(gramsci::LAYER_MAIN);
                if (mtx_dump) emitMatrix();
            }
        } else if (sel == "row" && argc == 1) {
            emitRow(static_cast<int>(atom_getfloat(&argv[0])));
        } else if (sel == "col" && argc >= 2) {
            int c = static_cast<int>(atom_getfloat(&argv[0]));
            if (c >= 0 && c < num_cols) {
                for (int r = 0; r < num_rows && r < argc - 1; ++r) {
                    grid[static_cast<size_t>(r)][static_cast<size_t>(c)] = atom_getfloat(&argv[r + 1]);
                }
                repaint(gramsci::LAYER_MAIN);
                if (mtx_dump) emitMatrix();
            }
        } else if (sel == "col" && argc == 1) {
            emitCol(static_cast<int>(atom_getfloat(&argv[0])));
        } else if (sel == "matrix") {
            if (argc >= 2) {
                int r_in = static_cast<int>(atom_getfloat(&argv[0]));
                int c_in = static_cast<int>(atom_getfloat(&argv[1]));
                setDimensions(r_in, c_in);
                int idx = 2;
                for (int r = 0; r < num_rows; ++r) {
                    for (int c = 0; c < num_cols; ++c) {
                        if (idx < argc) {
                            grid[static_cast<size_t>(r)][static_cast<size_t>(c)] = atom_getfloat(&argv[idx++]);
                        }
                    }
                }
                repaint(gramsci::LAYER_MAIN);
                if (mtx_dump) emitMatrix();
            } else {
                emitMatrix();
            }
        } else if (sel == "mtxdump" && argc > 0) {
            mtx_dump = (atom_getfloat(&argv[0]) != 0.0f);
        } else if (sel == "clear") {
            for (int r = 0; r < num_rows; ++r) {
                for (int c = 0; c < num_cols; ++c) grid[static_cast<size_t>(r)][static_cast<size_t>(c)] = 0.0f;
            }
            repaint(gramsci::LAYER_MAIN);
            if (mtx_dump) emitMatrix();
        } else if (sel == "fill") {
            for (int r = 0; r < num_rows; ++r) {
                for (int c = 0; c < num_cols; ++c) grid[static_cast<size_t>(r)][static_cast<size_t>(c)] = 1.0f;
            }
            repaint(gramsci::LAYER_MAIN);
            if (mtx_dump) emitMatrix();
        } else if (sel == "random") {
            std::uniform_int_distribution<int> dist(0, 1);
            for (int r = 0; r < num_rows; ++r) {
                for (int c = 0; c < num_cols; ++c) grid[static_cast<size_t>(r)][static_cast<size_t>(c)] = static_cast<float>(dist(rng));
            }
            repaint(gramsci::LAYER_MAIN);
            if (mtx_dump) emitMatrix();
        } else if (setCellColors(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // cellcolorons/off <row> <col> <color>, rowcolorons/off <row> <color>, colcolorons/off <col> <color>
    bool setCellColors(const std::string& sel, int argc, t_atom* argv) {
        std::string name = sel;
        if (name == "cell_color") name = "cellcolorons";
        else if (name == "row_color") name = "rowcolorons";
        else if (name == "col_color") name = "colcolorons";
        const bool lit = name.size() > 7 && name.compare(name.size() - 8, 8, "colorons") == 0;
        const bool empty = name.size() > 8 && name.compare(name.size() - 9, 9, "coloroffs") == 0;
        if (!lit && !empty) return false;
        const std::string target = name.substr(0, name.size() - (lit ? 8 : 9));
        const int keys = target == "cell" ? 2 : (target == "row" || target == "col") ? 1 : 0;
        if (keys == 0 || argc <= keys) return false;
        ColorOverrides& set = lit ? on_colors : off_colors;
        const int i = static_cast<int>(atom_getfloat(&argv[0]));
        const int j = keys == 2 ? static_cast<int>(atom_getfloat(&argv[1])) : 0;
        std::optional<gramsci::Color>* slot = nullptr;
        if (target == "cell" && i >= 0 && i < num_rows && j >= 0 && j < num_cols) slot = &set.cell[static_cast<size_t>(i * num_cols + j)];
        else if (target == "row" && i >= 0 && i < num_rows) slot = &set.row[static_cast<size_t>(i)];
        else if (target == "col" && i >= 0 && i < num_cols) slot = &set.col[static_cast<size_t>(i)];
        if (!slot) return false;
        // "none" gives the cell back to the row, column or general color
        if (argv[keys].a_type == A_SYMBOL && std::string(atom_getsymbol(&argv[keys])->s_name) == "none") slot->reset();
        else *slot = readColor(argc - keys, argv + keys, lit ? c_on : c_off);
        return true;
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "resetcolors" || sel == "colorreset") {
            on_colors.clear();
            off_colors.clear();
            return true;
        }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "mtxdump") mtx_dump = (v != 0.0f);
        else if (sel == "setrows") setDimensions(static_cast<int>(v), num_cols);
        else if (sel == "setcols") setDimensions(num_rows, static_cast<int>(v));
        else if (sel == "setsize" && argc >= 2) setDimensions(static_cast<int>(v), static_cast<int>(atom_getfloat(&argv[1])));
        else if (sel == "setcellsize") {
            cell_size = std::clamp(v, 3.0f, 200.0f);
            updateSizeFromCells();
        } else if (sel == "setnewargs" && argc >= 3) {
            cell_size = std::clamp(atom_getfloat(&argv[2]), 3.0f, 200.0f);
            setDimensions(static_cast<int>(v), static_cast<int>(atom_getfloat(&argv[1])));
            updateSizeFromCells();
        } else if (sel == "gap") {
            cell_gap = std::clamp(v, 0.0f, 50.0f);
            updateSizeFromCells();
        } else if (sel == "radius") cell_radius = std::clamp(v, 0.0f, 100.0f);
        else if (sel == "dark") {
            setThemeByName(v != 0.0f ? "dark" : "light");
        } else if (sel == "colorons") c_on = readColor(argc, argv, c_on);
        else if (sel == "coloroffs") c_off = readColor(argc, argv, c_off);
        else if (sel == "border") c_border = readColor(argc, argv, c_border);
        else if (sel == "showbg") show_bg = (v != 0.0f);
        else if (sel == "bg") {
            show_bg = !(argv[0].a_type == A_SYMBOL && std::string(atom_getsymbol(&argv[0])->s_name) == "none");
            if (show_bg) c_bg = readColor(argc, argv, c_bg);
        } else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void savePreset(StateWriter& w) {          // the cell values; colors are appearance
        for (size_t r = 0; r < grid.size(); ++r) {
            Atoms a{static_cast<float>(r)};
            for (const float v : grid[r]) a.f(v);
            w.msg("cells", a);
        }
    }
    // every cell, as after an edit, then the matrix if "Send matrix on change" is on
    void presetOutput() {
        for (int r = 0; r < num_rows; ++r)
            for (int c = 0; c < num_cols; ++c) emitChanged(r, c, grid[static_cast<size_t>(r)][static_cast<size_t>(c)]);
        if (mtx_dump) emitMatrix();
    }
    void saveState(StateWriter& w) {
        savePreset(w);
        w.msg("resetcolors");
        saveColors(w, on_colors, "cellcolorons", "rowcolorons", "colcolorons");
        saveColors(w, off_colors, "cellcoloroffs", "rowcoloroffs", "colcoloroffs");
    }
    void saveColors(StateWriter& w, const ColorOverrides& set, const char* cell, const char* row, const char* col) {
        for (size_t i = 0; i < set.cell.size(); ++i)
            if (set.cell[i]) {
                const float r = static_cast<float>(static_cast<int>(i) / set.cols);
                const float c = static_cast<float>(static_cast<int>(i) % set.cols);
                w.msg(cell, Atoms{r, c}.s(set.cell[i]->toHex()));
            }
        for (size_t i = 0; i < set.row.size(); ++i)
            if (set.row[i]) w.msg(row, Atoms{static_cast<float>(i)}.s(set.row[i]->toHex()));
        for (size_t i = 0; i < set.col.size(); ++i)
            if (set.col[i]) w.msg(col, Atoms{static_cast<float>(i)}.s(set.col[i]->toHex()));
    }
    // the values are put back without the output of `row`
    void restoreState(const char* s, int argc, t_atom* argv) {
        if (std::string(s) != "cells") { onAnything(0, gensym(s), argc, argv); return; }
        if (argc < 1) return;
        const int r = static_cast<int>(atom_getfloat(&argv[0]));
        if (r < 0 || r >= num_rows) return;
        for (int c = 0; c < num_cols && c + 1 < argc; ++c)
            grid[static_cast<size_t>(r)][static_cast<size_t>(c)] = atom_getfloat(&argv[c + 1]);
    }

    std::string propertyArgName(const std::string& m) const {
        if (m == "setrows") return "rows";
        if (m == "setcols") return "cols";
        if (m == "setcellsize") return "cellsize";
        if (m == "mtxdump") return "dump";
        return m;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addInt("Rows", "setrows", num_rows, 1, kMaxSide);
        b.addInt("Columns", "setcols", num_cols, 1, kMaxSide);
        b.addBool("Send matrix on change", "mtxdump", mtx_dump);

        b.section("Cells");
        b.addFloat("Cell size", "setcellsize", cell_size, 3.0f, 200.0f);
        b.addFloat("Gap", "gap", cell_gap, 0.0f, 50.0f);
        b.addFloat("Corner radius", "radius", cell_radius, 0.0f, 100.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addColor("Cells on", "colorons", c_on.toHex().c_str());
        b.addColor("Cells off", "coloroffs", c_off.toHex().c_str());
        b.addColor("Cell border", "border", c_border.toHex().c_str());
        b.addBool("Background", "showbg", show_bg);
        b.addColor("Background color", "bg", c_bg.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2emtx_ctl(void) {
    PxMtxCtl::registerClass("gr.mtx_ctl");
}
