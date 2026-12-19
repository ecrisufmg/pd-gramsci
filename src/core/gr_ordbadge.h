/**
 * @file gr_ordbadge.h
 * @brief The Ambisonics order badge of the objects that carry an Ambisonics bus, and its menu
 *
 * A badge at the right of the header shows the order and the channels ("ord 3, 16ch"); a click opens a grid with the
 * orders 0..8, "follow input" (ord auto) and, where it applies, "no Ambisonics" (plain multichannel). When the inlet
 * brings another number of channels than the order takes, the badge turns red ("ord 3, in 36ch").
 *
 * The look is the one of the value fields of gr.bus~: no solid fills, the text lit in the accent color (as a LED), a
 * thin outline and a faint tint for what is chosen or open; red for a mismatch.
 *
 * Usage (O is the object, for textWidth / drawTextCY):
 *   gramsci::ordbadge::Menu menu;                         // member: open + hover
 *   Box b = ordbadge::badgeBox(*this, W, headerH, text);  // where it goes
 *   ordbadge::drawBadge(*this, g, b, text, warn, menu.open, colors);
 *   if (menu.open) ordbadge::drawMenu(*this, g, W, H, headerH, selectedCode, menu.hover, withPlain, colors);
 *   ordbadge::cellAt(W, H, headerH, withPlain, x, y)      // code of the cell under the mouse
 */
#ifndef GR_ORDBADGE_H
#define GR_ORDBADGE_H

#include "gramsci.hpp"
#include "gr_amb.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace gramsci {
namespace ordbadge {

constexpr int kAuto = -1, kPlain = -2, kNone = -3;   // menu codes besides the orders 0..8

struct Box {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && px <= x + w && py >= y && py <= y + h; }
};

struct Colors {
    Color panel, cell, border, text, accent, warn;
};

struct Menu {
    bool open = false;
    int hover = kNone;
};

// order of a channel count, or -1 when it is not (order + 1)^2
inline int orderOf(int nch) {
    if (nch <= 0) return -1;
    const int o = amb::orderFromChannels(nch);
    return amb::channelsForOrder(o) == nch ? o : -1;
}

// text of the badge. ord: the order set (-1 = auto); plain: not Ambisonics; arriving: channels at the inlet (0 = not
// known yet); used: channels the object works with
inline std::string text(int ord, bool plain, int arriving, int used) {
    char b[64];
    if (plain) {
        if (used > 0) std::snprintf(b, sizeof b, "plain, %dch", used);
        else std::snprintf(b, sizeof b, "plain");
    } else if (ord >= 0) {
        if (arriving > 0 && arriving != amb::channelsForOrder(ord)) std::snprintf(b, sizeof b, "ord %d, in %dch", ord, arriving);
        else std::snprintf(b, sizeof b, "ord %d, %dch", ord, amb::channelsForOrder(ord));
    } else {
        const int io = orderOf(arriving);
        if (arriving <= 0) std::snprintf(b, sizeof b, "ord auto");
        else if (io >= 0) std::snprintf(b, sizeof b, "auto: ord %d, %dch", io, arriving);
        else std::snprintf(b, sizeof b, "auto: %dch", arriving);
    }
    return b;
}

constexpr float kFont = 8.0f;

// right-aligned in a header of height headerH, ending at `right`
template <class O>
Box badgeBox(const O& o, float right, float headerH, const std::string& t) {
    const float w = o.textWidth(t, kFont) + 20.0f;
    const float h = std::max(10.0f, std::min(16.0f, headerH - 4.0f));
    return {right - w, (headerH - h) * 0.5f, w, h};
}

template <class O>
void drawBadge(const O& o, Graphics& g, const Box& b, const std::string& t, bool warn, bool open, const Colors& c) {
    const Color lit = warn ? c.warn : c.accent;
    if (open || warn) {
        g.setColor(lit.withAlpha(0.18f));
        g.fillRoundedRect(b.x, b.y, b.w, b.h, 3.0f);
    }
    g.setColor(open || warn ? lit.withAlpha(0.85f) : c.border);
    g.strokeRoundedRect(b.x + 0.5f, b.y + 0.5f, b.w - 1.0f, b.h - 1.0f, 3.0f, 1.0f);
    const float cy = b.y + b.h * 0.5f;
    g.setColor(lit);
    o.drawTextCY(g, t, b.x + 6.0f, cy, b.w - 14.0f, kFont);
    // a small triangle pointing down (up while open)
    Path tri;
    const float tx = b.x + b.w - 8.0f, d = open ? -1.0f : 1.0f;
    tri.moveTo(tx - 2.5f, cy - 1.5f * d);
    tri.lineTo(tx + 2.5f, cy - 1.5f * d);
    tri.lineTo(tx, cy + 1.8f * d);
    tri.close();
    g.setColor(c.text.withAlpha(0.7f));
    g.fillPath(tri);
}

struct Cell {
    int code;
    Box r;
};

// three columns of orders, then "follow input" (not for an encoder: withAuto false) and, with plain, "no Ambisonics";
// under the header, at the right
inline std::vector<Cell> cells(float W, float H, float headerH, bool withPlain, Box* frame = nullptr, bool withAuto = true) {
    const float pad = 4.0f, gap = 3.0f;
    const float mw = std::min(W - 8.0f, 196.0f);
    const float top = headerH + 2.0f;
    const int rows = withAuto || withPlain ? 4 : 3;
    const float rh = std::clamp((H - top - 4.0f - 2.0f * pad - static_cast<float>(rows - 1) * gap) / static_cast<float>(rows), 11.0f, 17.0f);
    const float mx = W - mw - 4.0f;
    const float cw = (mw - 2.0f * pad - 2.0f * gap) / 3.0f;
    std::vector<Cell> v;
    for (int o = 0; o <= amb::kMaxOrder; ++o)
        v.push_back({o, {mx + pad + static_cast<float>(o % 3) * (cw + gap), top + pad + static_cast<float>(o / 3) * (rh + gap), cw, rh}});
    const float y3 = top + pad + 3.0f * (rh + gap);
    if (withPlain && withAuto) {
        const float hw = (mw - 2.0f * pad - gap) / 2.0f;
        v.push_back({kAuto, {mx + pad, y3, hw, rh}});
        v.push_back({kPlain, {mx + pad + hw + gap, y3, hw, rh}});
    } else if (withAuto || withPlain) {
        v.push_back({withAuto ? kAuto : kPlain, {mx + pad, y3, mw - 2.0f * pad, rh}});
    }
    if (frame) *frame = {mx, top, mw, 2.0f * pad + static_cast<float>(rows) * rh + static_cast<float>(rows - 1) * gap};
    return v;
}

inline int cellAt(float W, float H, float headerH, bool withPlain, float x, float y, bool withAuto = true) {
    for (const auto& c : cells(W, H, headerH, withPlain, nullptr, withAuto))
        if (c.r.contains(x, y)) return c.code;
    return kNone;
}

// the code of what is chosen now
inline int selectedCode(int ord, bool plain) { return plain ? kPlain : ord < 0 ? kAuto : ord; }

template <class O>
void drawMenu(const O& o, Graphics& g, float W, float H, float headerH, int selected, int hover, bool withPlain,
              const Colors& c, bool withAuto = true) {
    Box f;
    const auto list = cells(W, H, headerH, withPlain, &f, withAuto);
    g.setColor(c.panel);
    g.fillRoundedRect(f.x, f.y, f.w, f.h, 5.0f);
    g.setColor(c.border);
    g.strokeRoundedRect(f.x + 0.5f, f.y + 0.5f, f.w - 1.0f, f.h - 1.0f, 5.0f, 1.0f);
    for (const auto& e : list) {
        const bool sel = e.code == selected, hov = e.code == hover;
        g.setColor(sel ? c.accent.withAlpha(0.18f) : hov ? c.text.withAlpha(0.12f) : c.cell);
        g.fillRoundedRect(e.r.x, e.r.y, e.r.w, e.r.h, 3.0f);
        if (sel) {
            g.setColor(c.accent.withAlpha(0.85f));
            g.strokeRoundedRect(e.r.x + 0.5f, e.r.y + 0.5f, e.r.w - 1.0f, e.r.h - 1.0f, 3.0f, 1.0f);
        }
        std::string t;
        if (e.code == kAuto) t = "follow input";
        else if (e.code == kPlain) t = "no Ambisonics";
        else t = std::to_string(e.code) + "  " + std::to_string(amb::channelsForOrder(e.code)) + "ch";
        const float fs = e.r.h < 14.0f ? 7.5f : 8.5f;
        const float tw = o.textWidth(t, fs);
        g.setColor(sel ? c.accent : c.text.withAlpha(hov ? 1.0f : 0.8f));
        o.drawTextCY(g, t, e.r.x + std::max(2.0f, (e.r.w - tw) * 0.5f), e.r.y + e.r.h * 0.5f, e.r.w - 2.0f, fs);
    }
}

}  // namespace ordbadge
}  // namespace gramsci

#endif
