// Colors that override the general one for a column, a row or a single cell, shared by gr.mtx.ctl and gr.mtx.step
#pragma once

#include "gramsci.hpp"
#include <algorithm>
#include <optional>
#include <vector>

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

// Three numbers above 1 are r g b in 0..255 (as in mtxgui); otherwise h s b or #RRGGBB
inline gramsci::Color readCellColor(int argc, const t_atom* argv, const gramsci::Color& fallback) {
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
