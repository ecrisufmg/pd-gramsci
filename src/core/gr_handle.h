/**
 * @file gr_handle.h
 * @brief Handle styles shared by the sliders (gr.slider, gr.rslider, gr.gain~).
 *
 * A handle is drawn around a center point; `a` is its size along the travel and `c` its length across it.
 *   rect      0  rounded rectangle (the default)
 *   pill      1  the same, fully rounded
 *   round     2  a circle
 *   triangle  3  a marker on one side that points at the track
 *   line      4  a thin line across the track (minimal, like the fader of gr.dac~)
 *   elastic   5  a tall capsule with a groove, like the ends of an elastic zoom bar
 *   arrow     6  a triangle centered on the axis, pointing where the values grow (`dir` +1) or shrink (-1)
 *
 * Usage: along = handle::along(style, baseAlong, cross); handle::draw(g, style, cx, cy, along, cross, vertical, color);
 */
#ifndef GR_HANDLE_H
#define GR_HANDLE_H

#include "gramsci.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace gramsci {
namespace handle {

enum Style { kRect = 0, kPill = 1, kRound = 2, kTriangle = 3, kLine = 4, kElastic = 5, kArrow = 6, kCount = 7 };

inline const std::vector<const char*>& names() {
    static const std::vector<const char*> n{"rect", "pill", "round", "triangle", "line", "elastic", "arrow"};
    return n;
}

inline int parse(const std::string& s, int fallback) {
    for (size_t i = 0; i < names().size(); ++i)
        if (s == names()[i]) return static_cast<int>(i);
    if (s == "rectangle") return kRect;
    if (s == "circle" || s == "dot") return kRound;
    if (s == "tri") return kTriangle;
    if (s == "minimal") return kLine;
    if (s == "zoom") return kElastic;
    if (s == "pointer") return kArrow;
    return fallback;
}

// a message argument: a name or an index
inline int choose(int argc, const t_atom* argv, int fallback) {
    if (argc < 1) return fallback;
    if (argv[0].a_type == A_FLOAT) return std::clamp(static_cast<int>(argv[0].a_w.w_float), 0, kCount - 1);
    if (argv[0].a_type == A_SYMBOL) return parse(argv[0].a_w.w_symbol->s_name, fallback);
    return fallback;
}

// size along the travel; the base is the size the slider would use for a rectangle
inline float along(int style, float base, float cross) {
    switch (style) {
        case kRound: return std::max(base, std::min(cross, 14.0f));
        case kTriangle: return std::max(base, std::min(std::max(8.0f, cross * 0.6f), 14.0f));
        case kLine: return 4.0f;
        case kElastic: return std::max(base, 6.0f);
        case kArrow: return std::max(base, std::min(std::max(8.0f, cross * 0.5f), 12.0f));
        default: return base;
    }
}

inline void draw(Graphics& g, int style, float cx, float cy, float a, float c, bool vertical, const Color& col,
                 float radius = 2.0f, int dir = 1) {
    g.setColor(col);
    const float w = vertical ? c : a, h = vertical ? a : c;
    switch (style) {
        case kPill:
            g.fillRoundedRect(cx - w * 0.5f, cy - h * 0.5f, w, h, std::min(w, h) * 0.5f);
            break;
        case kRound: {
            const float d = std::max(4.0f, std::min(a, c));
            g.fillEllipse(cx - d * 0.5f, cy - d * 0.5f, d, d);
            break;
        }
        case kTriangle: {
            Path p;
            if (vertical) {            // the base on the left edge, the point at the track
                p.moveTo(cx - c * 0.5f, cy - a * 0.5f);
                p.lineTo(cx - c * 0.5f, cy + a * 0.5f);
                p.lineTo(cx + 1.0f, cy);
            } else {                   // the base on the top edge
                p.moveTo(cx - a * 0.5f, cy - c * 0.5f);
                p.lineTo(cx + a * 0.5f, cy - c * 0.5f);
                p.lineTo(cx, cy + 1.0f);
            }
            p.close();
            g.fillPath(p);
            break;
        }
        case kElastic: {
            g.fillRoundedRect(cx - w * 0.5f, cy - h * 0.5f, w, h, std::min(w, h) * 0.5f);
            g.setColor(Color(0, 0, 0, 89));   // black at 35% (the channels are bytes)
            if (vertical) g.fillRect(cx - w * 0.5f + 2.0f, cy - 0.5f, w - 4.0f, 1.0f);
            else          g.fillRect(cx - 0.5f, cy - h * 0.5f + 2.0f, 1.0f, h - 4.0f);
            break;
        }
        case kArrow: {
            const float k = std::max(4.0f, c * 0.6f) * 0.5f, d = static_cast<float>(dir >= 0 ? 1 : -1);
            Path p;
            if (vertical) {            // growing is up
                p.moveTo(cx - k, cy + d * a * 0.5f);
                p.lineTo(cx + k, cy + d * a * 0.5f);
                p.lineTo(cx, cy - d * a * 0.5f);
            } else {
                p.moveTo(cx - d * a * 0.5f, cy - k);
                p.lineTo(cx - d * a * 0.5f, cy + k);
                p.lineTo(cx + d * a * 0.5f, cy);
            }
            p.close();
            g.fillPath(p);
            break;
        }
        case kLine:
            g.fillRoundedRect(cx - w * 0.5f, cy - h * 0.5f, w, h, 1.5f);
            break;
        default:
            g.fillRoundedRect(cx - w * 0.5f, cy - h * 0.5f, w, h, radius);
            break;
    }
}

// The shape of the axis: flat, or a wedge that grows (1) or shrinks (2) along the scale of the values.
inline const std::vector<const char*>& axisNames() {
    static const std::vector<const char*> n{"flat", "grow", "shrink"};
    return n;
}

inline int parseAxis(const std::string& s, int fallback) {
    for (size_t i = 0; i < axisNames().size(); ++i)
        if (s == axisNames()[i]) return static_cast<int>(i);
    if (s == "wedge" || s == "up") return 1;
    if (s == "down") return 2;
    return fallback;
}

inline int chooseAxis(int argc, const t_atom* argv, int fallback) {
    if (argc < 1) return fallback;
    if (argv[0].a_type == A_FLOAT) return std::clamp(static_cast<int>(argv[0].a_w.w_float), 0, 2);
    if (argv[0].a_type == A_SYMBOL) return parseAxis(argv[0].a_w.w_symbol->s_name, fallback);
    return fallback;
}

// The wedge sits on the flat slot (kSlot px, sharing its straight edge): kThin thick at one end and axisMax()
// at the other, which depends on the width of the axis area `cross`.
constexpr float kSlot = 4.0f;
constexpr float kThin = 3.2f;
inline float axisMax(float cross) { return std::clamp(cross * 0.42f, 9.8f, 15.4f); }

// thickness of the axis at the visual position u (0 = minimum, 1 = maximum)
inline float axisThick(int mode, float u, float tmax) {
    u = std::clamp(u, 0.0f, 1.0f);
    return kThin + (tmax - kThin) * (mode == 1 ? u : 1.0f - u);
}

// A slice of the wedge between two points along the travel (px), with thickness t0 at a0 and t1 at a1. The
// straight side is the edge of the flat slot centred on `cc`; the other one grows upwards, or to the right when
// vertical.
inline void fillTaper(Graphics& g, bool vertical, float a0, float a1, float cc, float t0, float t1) {
    Path p;
    if (vertical) {
        const float base = cc - kSlot * 0.5f;
        p.moveTo(base, a0);
        p.lineTo(base, a1);
        p.lineTo(base + t1, a1);
        p.lineTo(base + t0, a0);
    } else {
        const float base = cc + kSlot * 0.5f;
        p.moveTo(a0, base);
        p.lineTo(a1, base);
        p.lineTo(a1, base - t1);
        p.lineTo(a0, base - t0);
    }
    p.close();
    g.fillPathSmooth(p);
}

}  // namespace handle
}  // namespace gramsci

#endif
