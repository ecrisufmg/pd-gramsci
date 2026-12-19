/**
 * @file gr_controls.h
 * @brief Drawing of the small controls shared by gr.switch, gr.radio and gr.ctl.
 *
 * Shapes and icons only: text is measured and drawn by the object.
 */
#pragma once

#include "gramsci.hpp"
#include "gr_handle.h"

#include <algorithm>
#include <string>

namespace gramsci {
namespace controls {

struct Ink {
    Color well, border, accent, accentInk, thumb, text;
    Color slider{};            // the handle color of gr.slider and gr.rslider
};

inline Ink inkFrom(const theme::Theme& t) {
    return {t.well, t.border, t.button, theme::contrastInk(t.button), t.textDim, t.text, t.slider};
}

inline void check(Graphics& g, float x, float y, float side, bool on, const Ink& k) {
    g.setColor(on ? k.accent : k.well);
    g.fillRoundedRect(x + 1.0f, y + 1.0f, side - 2.0f, side - 2.0f, 1.5f);
    g.setColor(on ? k.accent : k.border);
    g.strokeRoundedRect(x + 1.0f, y + 1.0f, side - 2.0f, side - 2.0f, 1.5f, 1.0f);
    if (on) {
        g.setColor(k.accentInk);
        g.drawLucideIcon("check", x + side * 0.18f, y + side * 0.18f, side * 0.64f, std::max(1.4f, side / 11.0f));
    }
}

// a lamp; with an icon, the icon lights up inside it
inline void led(Graphics& g, float x, float y, float side, bool on, const Ink& k, const std::string& icon = "") {
    if (on) {
        g.setColor(k.accent.withAlpha(0.30f));
        g.fillEllipse(x, y, side, side);
    }
    g.setColor(on ? k.accent : k.well);
    g.fillEllipse(x + 2.0f, y + 2.0f, side - 4.0f, side - 4.0f);
    g.setColor(on ? k.accent : k.border);
    g.strokeEllipse(x + 2.0f, y + 2.0f, side - 4.0f, side - 4.0f, 1.0f);
    if (!icon.empty()) {
        g.setColor(on ? k.accentInk : k.thumb);
        g.drawLucideIcon(icon, x + side * 0.27f, y + side * 0.27f, side * 0.46f, std::max(1.2f, side / 18.0f));
    }
}

// two keys, the pressed one lit: "I" above, "O" below
inline void rocker(Graphics& g, float x, float y, float w, float h, bool on, const Ink& k) {
    g.setColor(k.well);
    g.fillRoundedRect(x, y, w, h, 4.0f);
    g.setColor(k.accent);
    g.fillRoundedRect(x + 2.0f, on ? y + 2.0f : y + h * 0.5f, w - 4.0f, h * 0.5f - 2.0f, 3.0f);
    g.setColor(k.border);
    g.strokeRoundedRect(x, y, w, h, 4.0f, 1.0f);
    g.setColor(on ? k.accentInk : k.thumb);
    g.drawLine(x + w * 0.5f, y + h * 0.15f, x + w * 0.5f, y + h * 0.36f, 1.6f);
    const float r = std::min(w, h * 0.5f) * 0.26f;
    g.setColor(on ? k.thumb : k.accentInk);
    g.strokeEllipse(x + w * 0.5f - r, y + h * 0.74f - r, 2.0f * r, 2.0f * r, 1.4f);
}

// segmented "off | on": the object writes the two words
inline void pair(Graphics& g, float x, float y, float w, float h, bool on, const Ink& k) {
    g.setColor(k.well);
    g.fillRoundedRect(x, y, w, h, 5.0f);
    g.setColor(k.accent);
    g.fillRoundedRect(x + 2.0f + (on ? w * 0.5f - 2.0f : 0.0f), y + 2.0f, w * 0.5f - 2.0f, h - 4.0f, 4.0f);
    g.setColor(k.border);
    g.strokeRoundedRect(x, y, w, h, 5.0f, 1.0f);
}

inline void radioDot(Graphics& g, float cx, float cy, float r, bool on, const Ink& k) {
    g.setColor(k.well);
    g.fillEllipse(cx - r, cy - r, 2.0f * r, 2.0f * r);
    g.setColor(on ? k.accent : k.border);
    g.strokeEllipse(cx - r, cy - r, 2.0f * r, 2.0f * r, on ? 1.6f : 1.0f);
    if (on) {
        g.setColor(k.accent);
        g.fillEllipse(cx - r * 0.52f, cy - r * 0.52f, r * 1.04f, r * 1.04f);
    }
}

// as the default gr.slider: a box, a thin slot lit up to a rectangular handle
inline void slider(Graphics& g, float x, float y, float w, float h, float frac, const Ink& k) {
    frac = std::clamp(frac, 0.0f, 1.0f);
    const float hs = 8.0f, cy = y + h * 0.5f, cx = x + hs * 0.5f + frac * (w - hs);
    g.setColor(k.well);
    g.fillRoundedRect(x, y, w, h, 3.0f);
    if (cx > x + hs * 0.5f) {
        g.setColor(k.slider.withAlpha(0.55f));
        g.fillRoundedRect(x + hs * 0.5f, cy - 2.0f, cx - x - hs * 0.5f, 4.0f, 2.0f);
    }
    handle::draw(g, handle::kRect, cx, cy, hs, h - 4.0f, false, k.slider, 2.0f);
}

// as the default gr.rslider: the range lit between two handles
inline void rslider(Graphics& g, float x, float y, float w, float h, float lo, float hi, const Ink& k) {
    lo = std::clamp(lo, 0.0f, 1.0f);
    hi = std::clamp(hi, 0.0f, 1.0f);
    const float hs = 8.0f, cy = y + h * 0.5f;
    const float a = x + hs * 0.5f + lo * (w - hs), b = x + hs * 0.5f + hi * (w - hs);
    g.setColor(k.well);
    g.fillRoundedRect(x, y, w, h, 3.0f);
    g.setColor(k.slider.withAlpha(0.55f));
    g.fillRect(std::min(a, b), cy - 2.0f, std::fabs(b - a), 4.0f);
    handle::draw(g, handle::kRect, a, cy, hs, h - 4.0f, false, k.slider, 1.5f, -1);
    handle::draw(g, handle::kRect, b, cy, hs, h - 4.0f, false, k.slider, 1.5f, 1);
}

// square, with the circle that lights up, as Pd's bang
inline void bang(Graphics& g, float x, float y, float side, bool lit, const Ink& k) {
    g.setColor(k.well);
    g.fillRoundedRect(x, y, side, side, 2.0f);
    g.setColor(k.border);
    g.strokeRoundedRect(x, y, side, side, 2.0f, 1.0f);
    const float r = side * 0.34f, cx = x + side * 0.5f, cy = y + side * 0.5f;
    g.setColor(lit ? k.accent : k.well);
    g.fillEllipse(cx - r, cy - r, 2.0f * r, 2.0f * r);
    g.setColor(lit ? k.accent : k.thumb);
    g.strokeEllipse(cx - r, cy - r, 2.0f * r, 2.0f * r, 1.2f);
}

inline void chevron(Graphics& g, float cx, float cy, const Ink& k) {
    g.setColor(k.thumb);
    g.drawLine(cx - 3.5f, cy - 2.0f, cx, cy + 2.0f, 1.3f);
    g.drawLine(cx, cy + 2.0f, cx + 3.5f, cy - 2.0f, 1.3f);
}


}  // namespace controls
}  // namespace gramsci
