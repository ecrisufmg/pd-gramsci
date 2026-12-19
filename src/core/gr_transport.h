/**
 * @file gr_transport.h
 * @brief Shared look of the transport controls (the scheme of the gr.buf~ bar)
 *
 * Black bar, line icons and colors by state. The colors live in `Look`, so that a theme can replace
 * them without touching the drawing. Used by: playback, recording and clock controls.
 */
#ifndef GR_TRANSPORT_H
#define GR_TRANSPORT_H

#include "gramsci.hpp"
#include <algorithm>
#include <initializer_list>
#include <vector>

namespace gramsci {
namespace transport {

struct Look {
    Color bar{0, 0, 0, 255};
    Color icon{150, 160, 180, 255};    // idle buttons and text
    Color play{60, 195, 120, 255};     // playing, loop on
    Color pause{225, 175, 45, 255};
    Color rec{230, 60, 70, 255};
    Color head{60, 195, 120, 255};     // position mark
    Color rechead{230, 60, 70, 255};   // recording position mark
    float radius = 5.0f;
    float stroke = 1.4f;
};

// Transport colors from a theme (gr_theme.h)
inline Look lookFrom(const theme::Theme& t) {
    Look look;
    look.bar = t.surface;
    look.icon = t.textDim;
    look.play = t.play;
    look.pause = t.pause;
    look.rec = t.rec;
    look.head = t.playhead;
    look.rechead = t.rechead;
    return look;
}

enum class Button { Record, Play, Pause, Stop, Loop, Back, Forward };

struct State {
    bool recording = false;
    bool playing = false;
    bool paused = false;
    bool loop = false;
};

constexpr float kButtonSize = 16.0f;
constexpr float kButtonGap = 10.0f;

struct ButtonRect {
    Button id;
    float x, y, s;
    bool enabled = true;
    // clickable area a little larger than the icon
    bool contains(float px, float py) const {
        return px >= x - 3.0f && px <= x + s + 3.0f && py >= y - 3.0f && py <= y + s + 3.0f;
    }
};

// Buttons in a row from (x, y)
inline std::vector<ButtonRect> row(std::initializer_list<Button> ids, float x, float y,
                             float size = kButtonSize, float gap = kButtonGap) {
    std::vector<ButtonRect> out;
    for (Button id : ids) {
        out.push_back({id, x, y, size, true});
        x += size + gap;
    }
    return out;
}

inline void drawBar(Graphics& g, float x, float y, float w, float h, const Look& st) {
    g.setColor(st.bar);
    g.fillRoundedRect(x, y, w, h, st.radius);
}

// Record is lit while recording; Play shows pause lines (pause color) while playing and the play chevron
// (play color) when stopped or paused; Pause is the separate pause button
inline void drawButton(Graphics& g, const ButtonRect& b, const State& s, const Look& st) {
    const Color dim = st.icon.withAlpha(0.3f);
    const Color rest = b.enabled ? st.icon.withAlpha(0.85f) : dim;
    auto pauseLines = [&](const Color& c) {
        g.setColor(c);
        const float u = b.s / 24.0f;
        g.drawLine(b.x + 8.0f * u, b.y + 5.0f * u, b.x + 8.0f * u, b.y + 19.0f * u, 1.6f);
        g.drawLine(b.x + 16.0f * u, b.y + 5.0f * u, b.x + 16.0f * u, b.y + 19.0f * u, 1.6f);
    };
    switch (b.id) {
        case Button::Record:
            g.setColor(s.recording && b.enabled ? st.rec : rest);
            g.drawLucideIcon("circle", b.x, b.y, b.s, st.stroke, s.recording);
            break;
        case Button::Play:
            if (s.playing && !s.paused) {
                pauseLines(b.enabled ? st.pause : dim);
            } else {
                g.setColor(b.enabled ? st.play : dim);
                g.drawLucideIcon("chevron-right", b.x, b.y, b.s, 1.6f, false);
            }
            break;
        case Button::Pause:
            pauseLines(s.paused && b.enabled ? st.pause : rest);
            break;
        case Button::Stop:
            g.setColor(rest);
            g.drawLucideIcon("square", b.x, b.y, b.s, st.stroke, false);
            break;
        case Button::Loop:
            g.setColor(s.loop && b.enabled ? st.play : rest);
            g.drawLucideIcon("repeat-2", b.x, b.y, b.s, st.stroke, false);
            break;
        case Button::Back:
        case Button::Forward:
            g.setColor(rest);
            g.drawLucideIcon(b.id == Button::Back ? "rewind" : "fast-forward", b.x, b.y, b.s, st.stroke, false);
            break;
    }
}

// Position marker: short vertical bar with rounded corners, centered at (cx, cy)
inline void drawMarker(Graphics& g, float cx, float cy, const Color& color) {
    g.setColor(color);
    g.fillRoundedRect(cx - 2.0f, cy - 6.0f, 4.0f, 12.0f, 2.0f);
}

// Position track with marks at the ends and the marker at `frac` (0..1); cy = center of the line
inline void drawTrack(Graphics& g, float x, float cy, float w, float frac, const Look& st) {
    g.setColor(st.icon.withAlpha(0.35f));
    g.drawLine(x, cy, x + w, cy, 1.0f);
    g.drawLine(x, cy - 3.0f, x, cy + 3.0f, 1.0f);
    g.drawLine(x + w, cy - 3.0f, x + w, cy + 3.0f, 1.0f);
    drawMarker(g, x + std::clamp(frac, 0.0f, 1.0f) * w, cy, st.head);
}

// Recessed waveform well with zero-crossing guide line and border
inline void drawWaveWell(Graphics& g, float x, float y, float w, float h,
                         const Color& well, const Color& border, const Color& grid) {
    g.setColor(well);
    g.fillRoundedRect(x, y, w, h, 3.0f);
    g.setColor(grid);
    g.drawLine(x + 1.0f, y + h * 0.5f, x + w - 1.0f, y + h * 0.5f, 1.0f);
    g.setColor(border);
    g.strokeRoundedRect(x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, 3.0f, 1.0f);
}

// Peak columns centered inside the wave well
inline void drawMiniWave(Graphics& g, float x, float y, float w, float h,
                         const float* mn, const float* mx, int cols, const Color& wave) {
    if (!mn || !mx || cols <= 0 || w <= 4.0f || h <= 4.0f) return;
    const float mid = y + h * 0.5f;
    const float half = std::max(1.0f, h * 0.5f - 1.5f);
    const float uw = std::max(1.0f, w - 3.0f);
    const float sx = uw / static_cast<float>(cols);
    g.setColor(wave);
    for (int i = 0; i < cols; ++i) {
        const float hi = std::clamp(mx[i], -1.0f, 1.0f);
        const float lo = std::clamp(mn[i], -1.0f, 1.0f);
        const float y0 = mid - hi * half;
        const float y1 = mid - lo * half;
        const float px = x + 1.5f + (static_cast<float>(i) + 0.5f) * sx;
        g.drawLine(px, y0, px, std::max(y1, y0 + 1.0f), 1.0f);
    }
}

// Crisp vertical ruler with a small top cap over a mini waveform
inline void drawRuler(Graphics& g, float rx, float y, float h, const Color& color) {
    g.setColor(color);
    g.drawLine(rx, y + 1.0f, rx, y + h - 1.0f, 1.8f);
    g.fillRoundedRect(rx - 2.5f, y + 0.5f, 5.0f, 3.5f, 1.5f);
}

}  // namespace transport
}  // namespace gramsci

#endif
