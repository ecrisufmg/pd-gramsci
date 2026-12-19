/**
 * @file gr_plane.h
 * @brief Draggable points on a plane, with a radius of influence: the part shared by pan2d_ctl and nodes
 *
 * Gathers what both objects do the same way: looks (colors, header, bar), geometry of the square plane,
 * picking the point under the mouse, double click, cartesian and polar grids and the drawing of the handles.
 * World coordinates: x to the right, y up.
 */
#ifndef GR_PLANE_H
#define GR_PLANE_H

#include "gramsci.hpp"
#include "gr_transport.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace gramsci {
namespace plane {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kHandle = 7.0f;   // handle radius, in pixels

struct Point {
    float x = 0.0f, y = 0.0f;
    float r = 0.0f;               // radius of influence or of spread, in world units
    std::string name;             // label; empty = number
};

// ------------------------------------------------------------------ looks
struct Style {
    Color bg, header, border, grid, point, onPoint, hl, text;
    Color bar{0, 0, 0};
    Color barInk{150, 160, 180};
    bool dark = true;
    bool showHeader = true;
    bool showBar = true;
    bool expanded = true;
    int expandedH = 0;
    bool colorful = true;         // one color per point (variations of the base color)
    std::string label;

    void palette(bool isDark) {
        dark = isDark;
        bar = Color(0, 0, 0);
        barInk = Color(150, 160, 180);
        if (isDark) {
            bg = Color(30, 34, 44);      header = Color(24, 27, 35);    border = Color(55, 62, 78);
            grid = Color(58, 66, 84);    point = Color(111, 143, 224);  onPoint = Color(16, 18, 26);
            hl = Color(245, 195, 60);    text = Color(150, 160, 180);
        } else {
            bg = Color(240, 242, 246);   header = Color(228, 231, 238); border = Color(195, 200, 210);
            grid = Color(200, 206, 218); point = Color(60, 95, 190);    onPoint = Color(255, 255, 255);
            hl = Color(215, 140, 20);    text = Color(80, 90, 110);
        }
    }

    void theme(const gramsci::theme::Theme& t) {
        const gramsci::transport::Look look = gramsci::transport::lookFrom(t);
        dark = t.dark();
        bg = t.well;
        header = t.surface;
        border = t.border;
        grid = t.grid;
        point = t.graph;
        onPoint = gramsci::theme::contrastInk(t.graph);
        const int dr = t.led.r - t.graph.r, dg = t.led.g - t.graph.g, db = t.led.b - t.graph.b;
        hl = dr * dr + dg * dg + db * db < 60 * 60 ? t.text : t.led;
        text = t.text;
        bar = look.bar;
        barInk = look.icon;
    }

    // color of point i: the base color itself or hues spaced from it
    Color of(int i) const {
        if (!colorful || i <= 0) return point;
        const float h = point.h + 0.1459f * static_cast<float>(i);
        return Color::fromHSB(h - std::floor(h), std::clamp(point.s, 0.35f, 0.8f), std::clamp(point.v, 0.55f, 0.95f));
    }

    // common creation attributes (explicit colors win over the theme: call after useTheme)
    bool colorsFrom(const ArgParser& p) {
        const bool manual = p.hasFlag("bgcolor bg pointcolor accent hlcolor textcolor gridcolor");
        bg = p.getColor("bgcolor bg", bg);
        point = p.getColor("pointcolor accent", point);
        hl = p.getColor("hlcolor", hl);
        text = p.getColor("textcolor", text);
        grid = p.getColor("gridcolor", grid);
        return manual;
    }

    void flagsFrom(const ArgParser& p) {
        showHeader = p.getBool("header", true);
        showBar = p.getBool("bar", true);
        expanded = !p.getBool("collapsed", false);
        colorful = p.getBool("colorful", true);
        label = p.getText("label", label);
    }

    // common messages; returns false if the selector is not handled here ("dark" stays with the object, which clears the theme)
    bool message(const std::string& sel, int argc, t_atom* argv) {
        auto flag = [&](bool now) { return argc == 0 ? !now : atom_getfloat(&argv[0]) != 0.0f; };
        auto color = [&](Color& c) { c = Color::fromParam(argc, argv, c); };
        if (sel == "header") showHeader = flag(showHeader);
        else if (sel == "bar") showBar = flag(showBar);
        else if (sel == "colorful") colorful = flag(colorful);
        else if (sel == "label") label = atomsToText(argc, argv);
        else if (sel == "bgcolor") color(bg);
        else if (sel == "pointcolor") color(point);
        else if (sel == "hlcolor") color(hl);
        else if (sel == "textcolor") color(text);
        else if (sel == "gridcolor") color(grid);
        else return false;
        return true;
    }

    // "Colors" section of the properties panel; call after themeProperty(b)
    template <class Builder>
    void colorProperties(Builder& b) const {
        b.addBool("Dark theme", "set_dark", dark);
        b.addBool("One color per point", "set_colorful", colorful);
        b.addColor("Background", "set_bgcolor", bg.toHex().c_str());
        b.addColor("Points", "set_pointcolor", point.toHex().c_str());
        b.addColor("Highlight", "set_hlcolor", hl.toHex().c_str());
        b.addColor("Text", "set_textcolor", text.toHex().c_str());
        b.addColor("Grid", "set_gridcolor", grid.toHex().c_str());
    }
};

// ------------------------------------------------------------------ geometry
// Header on top, bar at the bottom and, in between, the largest square area that fits (centered)
struct Layout {
    float headerH, barY, barH;    // 0 = hidden
    float px, py, side;           // plano
    float x0 = 0.0f, y0 = 0.0f, span = 1.0f;   // world range shown: [x0, x0+span] x [y0, y0+span]
    float zx = 0.0f, zy = 0.0f, zh = 0.0f;     // zoom slider strip at the right (zh 0 = hidden)

    float scale() const { return side / span; }
    float sx(float x) const { return px + (x - x0) * scale(); }
    float sy(float y) const { return py + side - (y - y0) * scale(); }
    float wx(float x) const { return x0 + (x - px) / scale(); }
    float wy(float y) const { return y0 + (py + side - y) / scale(); }
};

constexpr float kHeaderH = 17.0f;
constexpr float kZoomW = 18.0f;              // width reserved for the zoom slider

inline bool inCollapseBtn(float W, float x) { return x >= W - 20.0f; }

inline void drawCollapseChevron(Graphics& g, float W, float cy, const Color& ink, bool expanded) {
    g.setColor(ink.withAlpha(0.75f));
    const float d = expanded ? 1.8f : -1.8f;
    g.drawLine(W - 14.0f, cy + d, W - 11.0f, cy - d, 1.4f);
    g.drawLine(W - 11.0f, cy - d, W - 8.0f, cy + d, 1.4f);
}

template <class Obj>
inline void setExpanded(Obj& o, Style& st, bool exp) {
    if (!st.showHeader) exp = true;
    if (st.expanded == exp) return;
    if (!exp) st.expandedH = std::max(o.height(), 80);
    st.expanded = exp;
    o.setSize(o.width(), exp ? std::max(st.expandedH, 80) : static_cast<int>(kHeaderH));
    o.repaint(LAYER_ALL);
}

inline Layout layout(float W, float H, const Style& st, float x0, float y0, float span, bool zoom = false) {
    Layout L;
    L.headerH = (!st.expanded || (st.showHeader && H >= 80.0f)) ? kHeaderH : 0.0f;
    L.barH = (st.expanded && st.showBar && H >= 100.0f) ? 22.0f : 0.0f;
    L.barY = H - L.barH - 1.0f;
    const float top = L.headerH > 0.0f ? L.headerH + 3.0f : 4.0f;
    const float bottom = L.barH > 0.0f ? L.barY - 3.0f : H - 4.0f;
    // a small object has no room for the slider
    const float right = zoom && W >= 100.0f && bottom - top >= 70.0f ? kZoomW : 0.0f;
    if (right > 0.0f) {
        L.zx = W - right - 2.0f;
        L.zy = top;
        L.zh = bottom - top;
    }
    L.side = std::max(10.0f, std::min(W - right - 8.0f, bottom - top));
    L.px = (W - right - L.side) * 0.5f;
    L.py = top + std::max(0.0f, (bottom - top - L.side) * 0.5f);
    L.x0 = x0;
    L.y0 = y0;
    L.span = span;
    return L;
}

// ------------------------------------------------------------------ mouse
enum class Part { None, Body, Edge };
struct Hit {
    int index = -1;
    Part part = Part::None;
};

// Handles first (the selected one wins where they overlap); then the rim of the circle, the selected one first
inline Hit hit(const std::vector<Point>& pts, const Layout& L, float x, float y, int selected) {
    Hit best;
    float bd = (kHandle + 2.0f) * (kHandle + 2.0f);
    const int n = static_cast<int>(pts.size());
    for (int i = 0; i < n; ++i) {
        const float dx = x - L.sx(pts[static_cast<size_t>(i)].x), dy = y - L.sy(pts[static_cast<size_t>(i)].y);
        float d = dx * dx + dy * dy;
        if (i == selected) d *= 0.6f;
        if (d <= bd) { bd = d; best = {i, Part::Body}; }
    }
    if (best.index >= 0) return best;
    auto onEdge = [&](int i) {
        const Point& p = pts[static_cast<size_t>(i)];
        const float rp = p.r * L.scale();
        return rp > kHandle + 2.0f && std::abs(std::hypot(x - L.sx(p.x), y - L.sy(p.y)) - rp) <= 4.0f;
    };
    if (selected >= 0 && selected < n && onEdge(selected)) return {selected, Part::Edge};
    for (int i = n - 1; i >= 0; --i)
        if (onEdge(i)) return {i, Part::Edge};
    return best;
}

struct ClickTimer {
    std::chrono::steady_clock::time_point last{};
    float x = -100.0f, y = -100.0f;
    // true on the second click of a double click
    bool press(float px, float py) {
        const auto now = std::chrono::steady_clock::now();
        const bool dbl = std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count() < 350 &&
                         std::abs(px - x) < 5.0f && std::abs(py - y) < 5.0f;
        last = dbl ? std::chrono::steady_clock::time_point{} : now;
        x = px;
        y = py;
        return dbl;
    }
};

// Alt in the convention of each program (the modifier bits differ)
inline bool altDown(int mods, bool plugdata) { return (mods & (plugdata ? 4 : 2)) != 0; }

// ------------------------------------------------------------------ zoom slider
// Optional vertical slider that sets the extent (half width of the area shown), on a logarithmic scale: up zooms in
// (smaller extent, larger circle or sphere). "+" and "-" step it, a double click on the track goes back to the
// extent of the creation arguments and Shift drags in fine steps.
struct ZoomSlider {
    float y0 = 0.0f;              // extent when the drag began
    float t0 = 0.0f;              // thumb position (0..1) when the drag began
    float press = 0.0f;           // mouse y when the drag began
    bool dragging = false;
    bool hover = false;

    static float trackTop(const Layout& L) { return L.zy + 16.0f; }
    static float trackBottom(const Layout& L) { return L.zy + L.zh - 28.0f; }
    static bool inside(const Layout& L, float x, float y) {
        return L.zh > 0.0f && x >= L.zx && y >= L.zy && y <= L.zy + L.zh;
    }
    static float position(float extent, float lo, float hi) {
        return std::clamp(std::log(std::max(extent, lo) / lo) / std::log(hi / lo), 0.0f, 1.0f);
    }
    // two decimals below 10 and one above: tidy numbers in the saved patch
    static float extentAt(float t, float lo, float hi) {
        const float v = lo * std::pow(hi / lo, std::clamp(t, 0.0f, 1.0f));
        const float k = v < 10.0f ? 100.0f : 10.0f;
        return std::clamp(std::round(v * k) / k, lo, hi);
    }

    // returns the new extent
    float pressed(const Layout& L, float y, float extent, float lo, float hi, float initial, bool dbl) {
        dragging = false;
        if (y < trackTop(L) - 4.0f) return std::clamp(extent / 1.25f, lo, hi);
        if (y > trackBottom(L) + 4.0f) return y > L.zy + L.zh - 11.0f ? extent : std::clamp(extent * 1.25f, lo, hi);
        if (dbl) return std::clamp(initial, lo, hi);
        const float len = std::max(1.0f, trackBottom(L) - trackTop(L));
        const bool onThumb = std::abs(y - (trackTop(L) + len * position(extent, lo, hi))) <= 6.0f;
        dragging = true;
        press = y;
        t0 = onThumb ? position(extent, lo, hi) : std::clamp((y - trackTop(L)) / len, 0.0f, 1.0f);
        y0 = onThumb ? extent : extentAt(t0, lo, hi);
        return y0;
    }

    float draggedTo(const Layout& L, float y, float lo, float hi, bool fine) const {
        if (y == press) return y0;
        const float len = std::max(1.0f, trackBottom(L) - trackTop(L));
        return extentAt(t0 + (y - press) / len * (fine ? 0.2f : 1.0f), lo, hi);
    }

    template <class Obj>
    void draw(Obj& o, Graphics& g, const Layout& L, const Style& st, float extent, float lo, float hi) const {
        if (L.zh <= 0.0f) return;
        const float cx = L.zx + kZoomW * 0.5f, top = trackTop(L), bottom = trackBottom(L);
        // opaque: sources outside the area shown may be drawn under the strip
        g.setColor(st.bg);
        g.fillRoundedRect(L.zx, L.zy, kZoomW, L.zh, 4.0f);
        const Color ink = st.text.withAlpha(hover || dragging ? 1.0f : 0.7f);
        g.setColor(ink);
        g.drawLine(cx - 3.5f, L.zy + 6.0f, cx + 3.5f, L.zy + 6.0f, 1.3f);
        g.drawLine(cx, L.zy + 2.5f, cx, L.zy + 9.5f, 1.3f);
        g.drawLine(cx - 3.5f, bottom + 10.0f, cx + 3.5f, bottom + 10.0f, 1.3f);
        const float y = top + (bottom - top) * position(extent, lo, hi);
        g.setColor(st.grid.withAlpha(0.9f));
        g.fillRoundedRect(cx - 1.5f, top, 3.0f, bottom - top, 1.5f);
        g.setColor(st.point);
        g.fillRoundedRect(cx - 1.5f, y, 3.0f, std::max(0.0f, bottom - y), 1.5f);
        g.setColor(dragging || hover ? st.hl : st.point);
        g.fillRoundedRect(cx - 6.0f, y - 3.5f, 12.0f, 7.0f, 3.0f);
        char b[16];
        std::snprintf(b, sizeof b, extent < 9.995f ? "%.3g" : "%.0f", static_cast<double>(extent));
        const float tw = o.textWidth(b, 6.5f);
        g.setColor(ink);
        o.drawTextCY(g, b, cx - tw * 0.5f, L.zy + L.zh - 5.0f, tw + 4.0f, 6.5f);
    }
};

// ------------------------------------------------------------------ distance rings
// Radii of the numbered rings (2, 3... in steps that keep at most five), shown when the extent is 2 or more
inline int ringStep(float extent) { return std::max(1, (static_cast<int>(extent + 1e-3f) + 4) / 5); }

inline std::vector<int> distanceRings(float extent) {
    std::vector<int> v;
    if (extent < 2.0f) return v;
    const int last = static_cast<int>(extent + 1e-3f), step = ringStep(extent);
    for (int k = std::max(2, step); k <= last; k += step) v.push_back(k);
    return v;
}

// ------------------------------------------------------------------ drawing
inline std::string number(float v) {
    char b[24];
    std::snprintf(b, sizeof b, std::abs(v) >= 100.0f ? "%.0f" : (std::abs(v) >= 10.0f ? "%.1f" : "%.2f"), static_cast<double>(v));
    return b;
}

inline void drawFrame(Graphics& g, float W, float H, const Style& st, bool vanillaBorder) {
    g.setColor(st.bg);
    g.fillRoundedRect(0.0f, 0.0f, W, H, 6.0f);
    if (vanillaBorder) {
        g.setColor(st.border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }
}

// Cartesian grid: lines every `step`, axes x = 0 and y = 0 stronger
inline void gridCartesian(Graphics& g, const Layout& L, const Style& st, float step) {
    const float x1 = L.x0 + L.span, y1 = L.y0 + L.span;
    for (int axis = 0; axis < 2; ++axis) {
        const float lo = axis == 0 ? L.x0 : L.y0, hi = axis == 0 ? x1 : y1;
        for (float k = std::ceil(lo / step - 1e-3f); k * step <= hi + 1e-4f; k += 1.0f) {
            const float v = k * step;
            g.setColor(std::abs(v) < 1e-4f ? st.text.withAlpha(0.4f) : st.grid.withAlpha(0.6f));
            if (axis == 0) g.drawLine(L.sx(v), L.py, L.sx(v), L.py + L.side, 1.0f);
            else g.drawLine(L.px, L.sy(v), L.px + L.side, L.sy(v), 1.0f);
        }
    }
}

// Polar grid around (0, 0): rings every `step` and spokes every `degrees`
inline void gridPolar(Graphics& g, const Layout& L, const Style& st, float step, int degrees) {
    const float cx = L.sx(0.0f), cy = L.sy(0.0f), half = L.side * 0.5f;
    for (int k = 1; static_cast<float>(k) * step * L.scale() <= half + 0.5f; ++k) {
        const float r = static_cast<float>(k) * step * L.scale();
        g.setColor(std::abs(static_cast<float>(k) * step - 1.0f) < 1e-3f ? st.text.withAlpha(0.4f) : st.grid.withAlpha(0.65f));
        g.strokeEllipse(cx - r, cy - r, 2.0f * r, 2.0f * r, 1.0f);
    }
    for (int d = 0; d < 360; d += degrees) {
        const float a = static_cast<float>(d) * kPi / 180.0f;
        g.setColor(d % 90 == 0 ? st.text.withAlpha(0.3f) : st.grid.withAlpha(0.55f));
        g.drawLine(cx, cy, cx + std::sin(a) * half, cy - std::cos(a) * half, 1.0f);
    }
}

// Circle of influence: `amount` (0..1) intensifies the fill
inline void drawZone(Graphics& g, const Layout& L, const Style& st, const Point& p, const Color& col, bool selected,
                     bool edgeHover, float amount) {
    const float r = p.r * L.scale();
    if (r < 1.0f) return;
    const float x = L.sx(p.x), y = L.sy(p.y);
    g.setColor(col.withAlpha(0.07f + 0.25f * std::clamp(amount, 0.0f, 1.0f)));
    g.fillEllipse(x - r, y - r, 2.0f * r, 2.0f * r);
    g.setColor(edgeHover ? st.hl : Color::lerp(st.bg, col, selected ? 0.85f : 0.45f));
    g.strokeEllipse(x - r, y - r, 2.0f * r, 2.0f * r, selected || edgeHover ? 1.4f : 1.0f);
}

template <class Obj>
void drawHandle(Obj& o, Graphics& g, const Layout& L, const Style& st, const Point& p, int index, const Color& col,
                bool selected, bool hover) {
    const float x = L.sx(p.x), y = L.sy(p.y), r = kHandle;
    if (hover) {
        g.setColor(st.hl);
        g.strokeEllipse(x - r - 2.5f, y - r - 2.5f, 2.0f * r + 5.0f, 2.0f * r + 5.0f, 1.2f);
    }
    g.setColor(selected ? col : st.bg);
    g.fillEllipse(x - r, y - r, 2.0f * r, 2.0f * r);
    g.setColor(col);
    g.strokeEllipse(x - r, y - r, 2.0f * r, 2.0f * r, 1.3f);
    const std::string n = std::to_string(index);
    const float tw = o.textWidth(n, 7.5f);
    g.setColor(selected ? st.onPoint : st.text);
    o.drawTextCY(g, n, x - tw * 0.5f, y, tw + 4.0f, 7.5f);
    if (!p.name.empty()) {
        const float nw = o.textWidth(p.name, 7.5f);
        g.setColor(st.text);
        o.drawTextCY(g, p.name, x - nw * 0.5f, y + r + 6.0f, nw + 4.0f, 7.5f);
    }
}

// Header: title on the left and a clickable text on the right
template <class Obj>
void drawHeader(Obj& o, Graphics& g, const Layout& L, const Style& st, float W, const std::string& title,
                const std::string& right) {
    const float cy = L.headerH * 0.5f;
    g.setColor(st.header);
    g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, L.headerH - (st.expanded ? 0.0f : 2.0f), 5.0f);
    if (st.expanded) {
        g.setColor(st.border.withAlpha(0.5f));
        g.drawLine(1.0f, L.headerH, W - 1.0f, L.headerH, 1.0f);
    }
    const float rw = o.textWidth(right, 7.5f);
    std::string t = title;
    while (t.size() > 1 && o.textWidth(t, 8.5f) > W - rw - 44.0f) t.pop_back();
    o.drawObjectName(g, t, 8.0f, cy, 8.5f, st.text, st.header);    // "gr." in the red of the name
    g.setColor(st.text.withAlpha(0.8f));
    o.drawTextCY(g, right, W - rw - 24.0f, cy, rw + 4.0f, 7.5f);
    drawCollapseChevron(g, W, cy, st.text, st.expanded);
}

// ------------------------------------------------------------------ bar
// Items in a row; the `right` ones sit against the right edge. What does not fit is left out.
struct Slot {
    int id;
    float x, w;
};

struct SlotSpec {
    int id;
    float w;
    float gap;                    // space before the item
};

inline std::vector<Slot> barLayout(float W, const std::vector<SlotSpec>& left, const std::vector<SlotSpec>& right) {
    std::vector<Slot> v;
    float end = W - 4.0f;
    for (auto it = right.rbegin(); it != right.rend(); ++it) {
        if (end - it->w < W * 0.55f) break;
        v.push_back({it->id, end - it->w, it->w});
        end -= it->w + it->gap;
    }
    float x = 6.0f;
    for (const auto& s : left) {
        if (x + s.gap + s.w > end) break;
        x += s.gap;
        v.push_back({s.id, x, s.w});
        x += s.w;
    }
    return v;
}

inline int slotAt(const std::vector<Slot>& slots, float x) {
    for (const auto& s : slots)
        if (x >= s.x - 2.0f && x <= s.x + s.w + 1.0f) return s.id;
    return -1;
}

inline void drawBar(Graphics& g, const Layout& L, const Style& st, float W) {
    g.setColor(st.bar);
    g.fillRoundedRect(1.0f, L.barY, W - 2.0f, L.barH, 5.0f);
}

inline void barIcon(Graphics& g, const Layout& L, const Slot& s, const char* name, float size, const Color& col) {
    g.setColor(col);
    g.drawLucideIcon(name, s.x + (s.w - size) * 0.5f, L.barY + (L.barH - size) * 0.5f, size, 1.4f, false);
}

template <class Obj>
void barText(Obj& o, Graphics& g, const Layout& L, const Slot& s, const std::string& t, const Color& col) {
    const float tw = o.textWidth(t, 8.0f);
    g.setColor(col);
    o.drawTextCY(g, t, s.x + (s.w - tw) * 0.5f, L.barY + L.barH * 0.5f, tw + 4.0f, 8.0f);
}

}  // namespace plane
}  // namespace gramsci

#endif
