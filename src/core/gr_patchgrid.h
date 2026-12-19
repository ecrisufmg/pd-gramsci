/**
 * @file gr_patchgrid.h
 * @brief Patchbay grid: rows (sources), columns (destinations), names and cells
 *
 * Only the geometry, the drawing and the mouse hit test; the connections belong to the object using it.
 */
#ifndef GR_PATCHGRID_H
#define GR_PATCHGRID_H

#include "gramsci.hpp"

namespace gramsci {

struct PatchGrid {
    float x = 0.0f, y = 0.0f, w = 1.0f, h = 1.0f;    // cell area
    float head = 15.0f;                              // height of the column numbers, above y
    int cols = 1, rows = 1;

    float cellWidth() const { return w / static_cast<float>(cols > 0 ? cols : 1); }
    float cellHeight() const { return h / static_cast<float>(rows > 0 ? rows : 1); }

    // cell under the point, clamped to the limits; row = -1 on the column numbers. False outside the grid.
    bool hit(float px, float py, int& row, int& col) const {
        if (px < x || py < y - head) return false;
        col = index((px - x) / cellWidth(), cols);
        row = py < y ? -1 : index((py - y) / cellHeight(), rows);
        return true;
    }

    // nearest cell, for a drag that leaves the grid
    void nearest(float px, float py, int& row, int& col) const {
        col = index((px - x) / cellWidth(), cols);
        row = index((py - y) / cellHeight(), rows);
    }

    struct Colors { Color text, grid, on, off; Color cell{0, 0, 0, 0}; };   // cell: fill, if not clear

    // column numbers (from 0); `silent` marks a column that is off; `measure(text, size)` and
    // `drawText(text, x, cy, size)` belong to the object, which knows the font
    template <class Silent, class Measure, class Text>
    void drawHeader(Graphics& g, const Colors& c, Silent&& silent, Measure&& measure, Text&& drawText) const {
        const float cw = cellWidth();
        const float fs = std::clamp(cw * 0.6f, 6.0f, 9.0f);
        const bool all = measure(std::to_string(cols - 1), 6.0f) <= cw + 1.0f;
        for (int k = 0; k < cols; ++k) {
            const float left = x + static_cast<float>(k) * cw;
            const bool mutedColumn = silent(k);
            if (mutedColumn) {
                g.setColor(c.off.withAlpha(0.25f));
                g.fillRoundedRect(left + 1.0f, y - head + 1.0f, std::max(1.0f, cw - 2.0f), head - 2.0f, 3.0f);
            }
            if (!all && k % 8 != 0) continue;                // too narrow: every eighth
            const std::string t = std::to_string(k);
            g.setColor(mutedColumn ? c.off : c.text.withAlpha(0.95f));
            drawText(t, left + (cw - measure(t, fs)) * 0.5f, y - head * 0.5f, fs);
        }
    }

    // `level(row, col)`: 0 disconnected, 1 connected, values in between during a fade;
    // `dim(col)`: column that does not sound (off, muted)
    template <class Level, class Dim>
    void drawCells(Graphics& g, const Colors& c, Level&& level, Dim&& dim) const {
        const float cw = cellWidth(), ch = cellHeight(), cell = std::min(cw, ch);
        const float round = std::min(3.0f, cell * 0.2f);
        for (int r = 0; r < rows; ++r) {
            for (int k = 0; k < cols; ++k) {
                const float left = x + static_cast<float>(k) * cw, top = y + static_cast<float>(r) * ch;
                const float bw = std::max(1.0f, cw - 2.0f), bh = std::max(1.0f, ch - 2.0f);
                if (c.cell.a > 0) {
                    g.setColor(c.cell.withAlpha(dim(k) ? 0.35f : 1.0f));
                    g.fillRoundedRect(left + 1.0f, top + 1.0f, bw, bh, round);
                }
                g.setColor(c.grid.withAlpha(dim(k) ? 0.35f : 1.0f));
                if (cell >= 5.0f) g.strokeRoundedRect(left + 1.5f, top + 1.5f, bw - 1.0f, bh - 1.0f, round, 1.0f);
                else g.fillRect(left + 1.0f, top + 1.0f, bw, bh);
                const float v = level(r, k);
                if (v <= 0.001f) continue;
                g.setColor((dim(k) ? c.text.withAlpha(0.45f) : c.on).withAlpha(std::clamp(0.15f + 0.85f * v, 0.0f, 1.0f)));
                g.fillRoundedRect(left + 1.0f, top + 1.0f, bw, bh, round);
            }
        }
    }

private:
    // converted after clamping: a value out of the range of int is undefined
    static int index(float v, int n) {
        if (!(v > 0.0f)) return 0;
        return v >= static_cast<float>(n - 1) ? n - 1 : static_cast<int>(v);
    }
};

}  // namespace gramsci

#endif
