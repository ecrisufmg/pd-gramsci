/**
 * @file knob.cpp
 * @brief Modern rotary knob with versatile styles and minimal mode for Pure Data and PlugData
 *
 * Supports:
 *  - 270-degree precision rotary arc sweep
 *  - Multiple styles:
 *      * arc (default): glowing sweep arc meter + center body + pointer dot & needle
 *      * arc_only: sleek glowing arc gauge ONLY, without any central body disc
 *      * line / pointer: modern flat dial disc with crisp radial needle
 *      * ticks / stepped: vintage studio console dial with radial tick marks
 *      * dot / flat: minimalist disc with recessed position indicator dot
 *      * ring / donut: hollow donut ring with active arc channel and needle
 *      * pie / wedge: filled radial pie sector indicator
 *  - Minimal mode (@min 1, @mode min, @compact 1): exact square bounding box fitting the knob edge-to-edge
 *  - Optional removal of center body disc in any arc style (@nobody 1, @body 0)
 *  - Interactive properties modal dialog via right-click Properties or message [dialog( / [properties(
 *  - Standard label/text color: #222222
 *  - Color themes (@theme, [theme name(, [; gramsci-theme name() or own light/dark (@dark) colors
 *  - Unipolar (0..1 or min..max) and Bipolar (-1..1, center at 12 o'clock)
 *  - Linear and logarithmic/exponential response curves (@curve, @exp)
 *  - Integrated value readout and units (@showval 1, @unit dB, @unit Hz, etc.)
 *  - Optional label (@label "Cutoff", @label "Gain")
 *  - Continuous bidirectional drag (up/right increases, down/left decreases)
 *  - Shift-key fine precision mode (8x)
 *  - Double-click to reset to default value (@default)
 *  - Resizable with responsive geometry
 */

#include "gramsci.hpp"
#include <cmath>
#include <algorithm>
#include <string>
#include <sstream>
#include <iomanip>
#include <thread>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum class KnobStyle {
    Arc,
    ArcOnly,
    Line,
    Ticks,
    Dot,
    Ring,
    Pie
};

class PxKnob : public gramsci::Object<PxKnob> {
public:
    static constexpr bool hasLoadbang() { return true; }
    float min_val = 0.0f;
    float max_val = 1.0f;
    float current_val = 0.0f;
    float default_val = 0.0f;
    bool bipolar = false;

    float exp_factor = 1.0f; // 1.0 = linear
    bool is_log = false;

    bool min_mode = false;
    bool no_body = false;
    KnobStyle style = KnobStyle::Arc;

    bool show_value = false;
    std::string unit;
    std::string label;

    double last_click_time = 0.0;

    gramsci::Color c_track;
    gramsci::Color c_accent;
    gramsci::Color c_pointer;
    gramsci::Color c_body;
    gramsci::Color c_text;
    gramsci::Color c_scale;     // outer scale arc of the line style
    gramsci::Color c_surface;   // box behind the knob, painted only if a theme asks for it
    bool show_bg = false;

    // The object's own colors
    void setTheme(bool isDark) {
        using gramsci::Color;
        c_track   = Color::fromHSB(0.0f, 0.0f, isDark ? 0.22f : 0.78f);
        c_accent  = Color::fromHSB(0.58f, isDark ? 0.68f : 0.70f, isDark ? 0.90f : 0.58f);
        c_pointer = Color::fromHSB(0.0f, 0.0f, isDark ? 0.98f : 0.15f);
        c_body    = Color::fromHSB(0.0f, 0.0f, isDark ? 0.14f : 0.93f);
        c_text    = isDark ? Color(0xEE, 0xEE, 0xEE) : Color(0x22, 0x22, 0x22);
        c_scale   = Color(0, 0, 0);
        show_bg   = false;
    }

    void onTheme(const gramsci::theme::Theme& t) {
        show_bg   = t.background;
        c_surface = t.surface;
        // the unlit arc and ticks are thin: a little of the text color keeps them visible
        c_track   = gramsci::Color::lerp(t.well, t.textDim, 0.22f);
        c_scale   = t.border;
        c_accent  = t.slider;    // the arc and the pointer, as the handle of a slider
        c_pointer = t.text;
        c_body    = t.raised;
        c_text    = t.text;
    }

    static KnobStyle parseStyle(const std::string& st) {
        if (st == "arc_only" || st == "only_arc" || st == "bare" || st == "bare_arc" || st == "no_body" || st == "arc_bare") {
            return KnobStyle::ArcOnly;
        }
        if (st == "line" || st == "pointer" || st == "needle") return KnobStyle::Line;
        if (st == "ticks" || st == "stepped" || st == "vintage" || st == "notched") return KnobStyle::Ticks;
        if (st == "dot" || st == "flat") return KnobStyle::Dot;
        if (st == "ring" || st == "donut") return KnobStyle::Ring;
        if (st == "pie" || st == "wedge") return KnobStyle::Pie;
        return KnobStyle::Arc;
    }

    void setup(const gramsci::ArgParser& parser) {
        style = parseStyle(parser.getString("style", "arc"));
        no_body = (style == KnobStyle::ArcOnly) || parser.hasFlag("nobody nocenter") || (parser.hasFlag("body") && !parser.getBool("body", true));

        // Minimal mode check without colliding with numeric min_val
        bool has_compact = parser.hasFlag("compact minimal") || parser.getString("mode", "") == "min" || parser.getString("mode", "") == "compact";
        bool has_min_flag = parser.hasFlag("min");
        bool has_max_flag = parser.hasFlag("max maximum");

        if (has_compact) {
            min_mode = true;
        } else if (has_min_flag && !has_max_flag) {
            float min_arg = parser.getFloat("min", -9999.0f);
            if (min_arg == 1.0f || min_arg == -9999.0f) {
                min_mode = true;
            }
        }

        bipolar = parser.getBool("bipolar bi", false);

        // Parse numeric range
        if (has_max_flag) {
            min_val = parser.getFloat("min minimum minval", bipolar ? -1.0f : 0.0f);
            max_val = parser.getFloat("max maximum maxval", 1.0f);
        } else if (parser.hasFlag("range")) {
            min_val = parser.getFloat("min", bipolar ? -1.0f : 0.0f);
            max_val = parser.getFloat("max", 1.0f);
        } else if (!min_mode && has_min_flag) {
            min_val = parser.getFloat("min minimum", bipolar ? -1.0f : 0.0f);
            max_val = 1.0f;
        } else {
            min_val = bipolar ? -1.0f : 0.0f;
            max_val = 1.0f;
        }

        // Safety: guarantee max_val > min_val so the knob is NEVER frozen
        if (max_val <= min_val) {
            max_val = min_val + 1.0f;
        }

        default_val = parser.getFloat("default def", bipolar ? 0.0f : min_val);
        current_val = default_val;

        std::string curve_str = parser.getString("curve mode", "lin");
        if (curve_str == "log" || curve_str == "exponential") {
            is_log = true;
        } else {
            exp_factor = parser.getFloat("exp", 1.0f);
        }

        show_value = parser.getBool("showval showvalue val", false);
        unit = parser.getString("unit", "");
        label = parser.getString("label text", "");

        // First positional arg as label, size or default
        if (parser.positionalCount() > 0) {
            const auto& p0 = parser.positional()[0];
            if (p0.is_symbol && label.empty()) label = p0.s;
            else if (!p0.is_symbol) {
                if (p0.f >= 12.0f && !parser.hasFlag("size s")) {
                    // Positional number >= 12 can be size
                } else {
                    current_val = p0.f;
                }
            }
        }

        float defSz = min_mode ? 36.0f : 44.0f;
        if (parser.positionalCount() > 0 && !parser.positional()[0].is_symbol && parser.positional()[0].f >= 12.0f) {
            defSz = parser.positional()[0].f;
        }
        float sz = parser.getFloat("size s", defSz);
        float w = parser.getFloat("width w", sz);
        float defH = min_mode ? w : ((show_value || !label.empty())
                                      ? (w + (label.empty() ? 0.0f : 12.0f) + (show_value ? 12.0f : 0.0f))
                                      : w);
        float h = parser.getFloat("height h", defH);
        setSize(w, h);
        setResizable(true, 16, 16, false);

        setTheme(parser.getBool("dark", false));
        useTheme(parser);
        // explicit colors win over the theme
        c_track   = colorArg(parser, "trackcolor track", c_track);
        c_accent  = colorArg(parser, "accent color", c_accent);
        c_pointer = colorArg(parser, "pointercolor pointer", c_pointer);
        c_body    = colorArg(parser, "body bgcolor bg", c_body);
        c_text    = colorArg(parser, "textcolor fg text color labelcolor", c_text);

        createInlets(1);
        createOutlets(1);
    }

    void onResized(int, int) {
        repaint(gramsci::LAYER_MAIN);
    }

    float valueToNorm(float val) const {
        if (max_val <= min_val) return 0.0f;
        float v = std::clamp(val, min_val, max_val);
        float norm = (v - min_val) / (max_val - min_val);
        if (is_log && min_val > 0.0f && max_val > 0.0f) {
            norm = std::log(v / min_val) / std::log(max_val / min_val);
        } else if (exp_factor != 1.0f) {
            norm = std::pow(norm, 1.0f / exp_factor);
        }
        return std::clamp(norm, 0.0f, 1.0f);
    }

    float normToValue(float norm) const {
        norm = std::clamp(norm, 0.0f, 1.0f);
        if (is_log && min_val > 0.0f && max_val > 0.0f) {
            return min_val * std::exp(norm * std::log(max_val / min_val));
        }
        if (exp_factor != 1.0f) {
            norm = std::pow(norm, exp_factor);
        }
        return min_val + norm * (max_val - min_val);
    }

    void setValue(float v, bool emitOutput) {
        current_val = std::clamp(v, min_val, max_val);
        repaint(gramsci::LAYER_MAIN);
        if (emitOutput) {
            outletFloat(0, current_val);
        }
    }

    void mousePressed(float /*x*/, float /*y*/, int /*btn*/, int mods) {
        double now = clock_getlogicaltime();
        if ((now - last_click_time) < 300.0) { // double click: reset to default
            setValue(default_val, true);
            last_click_time = 0.0;
            return;
        }
        last_click_time = now;
        (void)mods;
    }

    void mouseDragged(float /*x*/, float /*y*/, float dx, float dy, int mods) {
        float norm = valueToNorm(current_val);
        float sensitivity = (mods & 1) ? 0.0005f : 0.004f; // Shift = fine precision
        float delta = dx - dy; // right (+dx) and up (-dy) increase; left (-dx) and down (+dy) decrease
        norm += delta * sensitivity;
        setValue(normToValue(norm), true);
    }

    static void strokeArc(gramsci::Graphics& g, float cx, float cy, float r,
                          float start_rad, float end_rad, float width) {
        if (std::abs(end_rad - start_rad) < 0.005f) return;
        gramsci::Path arc;
        int steps = std::max(3, static_cast<int>(std::abs(end_rad - start_rad) * r / 2.0f));
        for (int i = 0; i <= steps; ++i) {
            float a = start_rad + (end_rad - start_rad) * (static_cast<float>(i) / static_cast<float>(steps));
            float px = cx + std::cos(a) * r;
            float py = cy + std::sin(a) * r;
            if (i == 0) arc.moveTo(px, py);
            else arc.lineTo(px, py);
        }
        g.strokePath(arc, width);
    }

    void draw(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        float label_h = (!min_mode && !label.empty()) ? 12.0f : 0.0f;
        float value_h = (!min_mode && show_value) ? 12.0f : 0.0f;
        float avail_h = std::max(8.0f, h - label_h - value_h);

        float cx = w * 0.5f;
        float cy = min_mode ? (h * 0.5f) : ((!label.empty()) ? (label_h + avail_h * 0.5f) : (avail_h * 0.5f));

        float outer_radius = min_mode
            ? std::max(4.0f, std::min(w * 0.5f, h * 0.5f) - 1.5f)
            : std::max(6.0f, std::min(w * 0.5f, avail_h * 0.5f) - ((label_h > 0.0f || value_h > 0.0f) ? 2.5f : 1.5f));

        const float a_min = static_cast<float>(0.75 * M_PI);
        const float a_max = static_cast<float>(2.25 * M_PI);
        const float a_center = static_cast<float>(1.50 * M_PI); // 270 deg = 12 o'clock

        float norm = valueToNorm(current_val);
        float a_val = a_min + norm * (a_max - a_min);

        if (show_bg) {
            g.setColor(c_surface);
            g.fillRoundedRect(0.0f, 0.0f, w, h, 4.0f);
        }

        switch (style) {
            case KnobStyle::ArcOnly: {
                // Arc only style: no central circle, pure glowing gauge arc
                float arc_w = std::max(2.5f, outer_radius * 0.20f);
                float arc_r = outer_radius - arc_w * 0.5f;

                g.setColor(c_track);
                strokeArc(g, cx, cy, arc_r, a_min, a_max, arc_w);

                g.setColor(c_accent);
                if (bipolar) {
                    if (a_val >= a_center) strokeArc(g, cx, cy, arc_r, a_center, a_val, arc_w);
                    else strokeArc(g, cx, cy, arc_r, a_val, a_center, arc_w);
                } else {
                    strokeArc(g, cx, cy, arc_r, a_min, a_val, arc_w);
                }

                // Pointer dot on arc
                float dot_r = std::max(1.8f, arc_w * 0.50f);
                float dot_x = cx + std::cos(a_val) * arc_r;
                float dot_y = cy + std::sin(a_val) * arc_r;
                g.setColor(c_pointer);
                g.fillEllipse(dot_x - dot_r, dot_y - dot_r, dot_r * 2.0f, dot_r * 2.0f);

                // Inward radial tick
                float t_in = arc_r - arc_w * 0.5f - 3.0f;
                float t_out = arc_r - arc_w * 0.5f;
                g.drawLine(cx + std::cos(a_val) * t_in, cy + std::sin(a_val) * t_in,
                           cx + std::cos(a_val) * t_out, cy + std::sin(a_val) * t_out, 1.8f);
                break;
            }
            case KnobStyle::Line: {
                // Line / pointer style: modern flat dial with crisp radial needle
                float dial_r = outer_radius - 1.0f;
                g.setColor(c_scale);
                strokeArc(g, cx, cy, outer_radius, a_min, a_max, 1.5f);
                g.setColor(c_accent);
                if (bipolar) {
                    if (a_val >= a_center) strokeArc(g, cx, cy, outer_radius, a_center, a_val, 2.0f);
                    else strokeArc(g, cx, cy, outer_radius, a_val, a_center, 2.0f);
                } else {
                    strokeArc(g, cx, cy, outer_radius, a_min, a_val, 2.0f);
                }
                if (!no_body) {
                    g.setColor(c_body);
                    g.fillEllipse(cx - dial_r, cy - dial_r, dial_r * 2.0f, dial_r * 2.0f);
                    g.setColor(c_track);
                    g.strokeEllipse(cx - dial_r, cy - dial_r, dial_r * 2.0f, dial_r * 2.0f, 1.0f);
                }

                float in_r = dial_r * 0.20f;
                float out_r = dial_r - 2.0f;
                g.setColor(c_pointer);
                g.drawLine(cx + std::cos(a_val) * in_r, cy + std::sin(a_val) * in_r,
                           cx + std::cos(a_val) * out_r, cy + std::sin(a_val) * out_r, 2.0f);

                if (!no_body) {
                    float cap_r = std::max(2.0f, dial_r * 0.14f);
                    g.setColor(c_track);
                    g.fillEllipse(cx - cap_r, cy - cap_r, cap_r * 2.0f, cap_r * 2.0f);
                }
                break;
            }
            case KnobStyle::Ticks: {
                // Ticks / Stepped style: vintage studio console
                const int num_ticks = 15;
                float tick_len = std::max(3.0f, outer_radius * 0.18f);
                float r_outer_tick = outer_radius;
                float r_inner_tick = outer_radius - tick_len;
                float dial_r = r_inner_tick - 2.5f;

                for (int i = 0; i < num_ticks; ++i) {
                    float a_t = a_min + (static_cast<float>(i) / static_cast<float>(num_ticks - 1)) * (a_max - a_min);
                    bool active = false;
                    if (bipolar) {
                        float mid_t = (a_min + a_max) * 0.5f;
                        active = (a_val >= mid_t) ? (a_t >= mid_t && a_t <= a_val + 0.02f)
                                                  : (a_t <= mid_t && a_t >= a_val - 0.02f);
                    } else {
                        active = (a_t <= a_val + 0.02f);
                    }
                    g.setColor(active ? c_accent : c_track);
                    float w_t = active ? 1.8f : 1.2f;
                    g.drawLine(cx + std::cos(a_t) * r_inner_tick, cy + std::sin(a_t) * r_inner_tick,
                               cx + std::cos(a_t) * r_outer_tick, cy + std::sin(a_t) * r_outer_tick, w_t);
                }

                if (!no_body && dial_r > 3.0f) {
                    g.setColor(c_body);
                    g.fillEllipse(cx - dial_r, cy - dial_r, dial_r * 2.0f, dial_r * 2.0f);
                    g.setColor(c_track);
                    g.strokeEllipse(cx - dial_r, cy - dial_r, dial_r * 2.0f, dial_r * 2.0f, 1.0f);
                    g.setColor(c_pointer);
                    g.drawLine(cx + std::cos(a_val) * (dial_r * 0.25f), cy + std::sin(a_val) * (dial_r * 0.25f),
                               cx + std::cos(a_val) * (dial_r - 2.0f), cy + std::sin(a_val) * (dial_r - 2.0f), 2.0f);
                }
                break;
            }
            case KnobStyle::Dot: {
                // Minimal flat disc with position dot
                float dial_r = outer_radius - 1.0f;
                if (!no_body) {
                    g.setColor(c_body);
                    g.fillEllipse(cx - dial_r, cy - dial_r, dial_r * 2.0f, dial_r * 2.0f);
                    g.setColor(c_track);
                    g.strokeEllipse(cx - dial_r, cy - dial_r, dial_r * 2.0f, dial_r * 2.0f, 1.2f);
                }

                float dot_dist = dial_r * 0.68f;
                float dot_r = std::max(2.0f, dial_r * 0.12f);
                float px = cx + std::cos(a_val) * dot_dist;
                float py = cy + std::sin(a_val) * dot_dist;
                g.setColor(c_accent);
                g.fillEllipse(px - dot_r, py - dot_r, dot_r * 2.0f, dot_r * 2.0f);
                break;
            }
            case KnobStyle::Ring: {
                // Hollow donut ring
                float ring_w = std::max(3.0f, outer_radius * 0.26f);
                float r_mid = outer_radius - ring_w * 0.5f;

                g.setColor(c_track);
                strokeArc(g, cx, cy, r_mid, a_min, a_max, ring_w);

                g.setColor(c_accent);
                if (bipolar) {
                    if (a_val >= a_center) strokeArc(g, cx, cy, r_mid, a_center, a_val, ring_w);
                    else strokeArc(g, cx, cy, r_mid, a_val, a_center, ring_w);
                } else {
                    strokeArc(g, cx, cy, r_mid, a_min, a_val, ring_w);
                }

                float p_in = outer_radius - ring_w - 0.5f;
                float p_out = outer_radius + 0.5f;
                g.setColor(c_pointer);
                g.drawLine(cx + std::cos(a_val) * p_in, cy + std::sin(a_val) * p_in,
                           cx + std::cos(a_val) * p_out, cy + std::sin(a_val) * p_out, 2.2f);
                break;
            }
            case KnobStyle::Pie: {
                // Filled circular pie sector
                float pie_r = outer_radius - 1.5f;
                g.setColor(c_track);
                g.strokeEllipse(cx - pie_r, cy - pie_r, pie_r * 2.0f, pie_r * 2.0f, 1.0f);
                if (!no_body) {
                    g.setColor(c_body);
                    g.fillEllipse(cx - pie_r, cy - pie_r, pie_r * 2.0f, pie_r * 2.0f);
                }

                float start_a = bipolar ? a_center : a_min;
                float end_a = a_val;
                if (std::abs(end_a - start_a) > 0.02f) {
                    float a0 = std::min(start_a, end_a);
                    float a1 = std::max(start_a, end_a);
                    gramsci::Path pie;
                    pie.moveTo(cx, cy);
                    int steps = std::max(3, static_cast<int>((a1 - a0) * pie_r / 2.5f));
                    for (int i = 0; i <= steps; ++i) {
                        float a = a0 + (a1 - a0) * (static_cast<float>(i) / static_cast<float>(steps));
                        pie.lineTo(cx + std::cos(a) * pie_r, cy + std::sin(a) * pie_r);
                    }
                    pie.close();
                    g.setColor(c_accent);
                    g.fillPath(pie);
                }
                g.setColor(c_pointer);
                g.drawLine(cx, cy, cx + std::cos(a_val) * pie_r, cy + std::sin(a_val) * pie_r, 1.8f);
                break;
            }
            case KnobStyle::Arc:
            default: {
                // Classic / modern arc
                float arc_w = std::max(2.0f, outer_radius * 0.16f);
                float arc_r = outer_radius - arc_w * 0.5f;
                float body_r = arc_r - arc_w * 0.5f - 2.0f;

                if (!no_body && body_r > 4.0f) {
                    g.setColor(c_body);
                    g.fillEllipse(cx - body_r, cy - body_r, body_r * 2.0f, body_r * 2.0f);
                    g.setColor(c_track);
                    g.strokeEllipse(cx - body_r, cy - body_r, body_r * 2.0f, body_r * 2.0f, 1.0f);
                }

                g.setColor(c_track);
                strokeArc(g, cx, cy, arc_r, a_min, a_max, arc_w);

                g.setColor(c_accent);
                if (bipolar) {
                    if (a_val >= a_center) strokeArc(g, cx, cy, arc_r, a_center, a_val, arc_w);
                    else strokeArc(g, cx, cy, arc_r, a_val, a_center, arc_w);
                } else {
                    strokeArc(g, cx, cy, arc_r, a_min, a_val, arc_w);
                }

                float dot_r = std::max(1.5f, arc_w * 0.45f);
                float dot_x = cx + std::cos(a_val) * arc_r;
                float dot_y = cy + std::sin(a_val) * arc_r;
                g.setColor(c_pointer);
                g.fillEllipse(dot_x - dot_r, dot_y - dot_r, dot_r * 2.0f, dot_r * 2.0f);

                if (!no_body && body_r > 7.0f) {
                    float t_in = body_r * 0.35f;
                    float t_out = body_r - 2.0f;
                    g.setColor(c_pointer);
                    g.drawLine(cx + std::cos(a_val) * t_in, cy + std::sin(a_val) * t_in,
                               cx + std::cos(a_val) * t_out, cy + std::sin(a_val) * t_out, 1.5f);
                }
                break;
            }
        }

        // Text Label
        if (!min_mode && !label.empty()) {
            g.setColor(c_text);
            float fs = 8.5f;
            float tw = textWidth(label, fs);
            drawTextCY(g, label, std::max(2.0f, (w - tw) * 0.5f), 6.0f, tw + 4.0f, fs);
        }

        // Value Readout
        if (!min_mode && show_value) {
            g.setColor(c_text);
            std::ostringstream ss;
            if (std::abs(current_val) < 10.0f) ss << std::fixed << std::setprecision(2) << current_val;
            else if (std::abs(current_val) < 100.0f) ss << std::fixed << std::setprecision(1) << current_val;
            else ss << std::fixed << std::setprecision(0) << current_val;
            if (!unit.empty()) ss << " " << unit;
            std::string val_str = ss.str();
            float fs = 8.0f;
            float tw = textWidth(val_str, fs);
            drawTextCY(g, val_str, std::max(2.0f, (w - tw) * 0.5f), h - 6.0f, tw + 4.0f, fs);
        }
    }

    void onFloat(int, float f) {
        setValue(f, true);
    }

    void onBang(int) {
        outletFloat(0, current_val);
    }

    int getStyleIndex() const {
        switch (style) {
            case KnobStyle::Arc: return 0;
            case KnobStyle::ArcOnly: return 1;
            case KnobStyle::Line: return 2;
            case KnobStyle::Ticks: return 3;
            case KnobStyle::Dot: return 4;
            case KnobStyle::Ring: return 5;
            case KnobStyle::Pie: return 6;
            default: return 0;
        }
    }

    void setStyleFromIndex(int idx) {
        switch (idx) {
            case 0: style = KnobStyle::Arc; no_body = false; break;
            case 1: style = KnobStyle::ArcOnly; no_body = true; break;
            case 2: style = KnobStyle::Line; break;
            case 3: style = KnobStyle::Ticks; break;
            case 4: style = KnobStyle::Dot; break;
            case 5: style = KnobStyle::Ring; break;
            case 6: style = KnobStyle::Pie; break;
            default: style = KnobStyle::Arc; break;
        }
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        w.msg("set", {current_val});
        w.msg("default", {default_val});
    }
    void savePreset(StateWriter& w) { w.msg("set", {current_val}); }     // the reset value is a setting
    void presetOutput() { outletFloat(0, current_val); }

    std::string propertyArgName(const std::string& m) const {
        if (m == "set_min_mode") return "compact";
        return m.rfind("set_", 0) == 0 ? m.substr(4) : m;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addFloat("Minimum", "set_min", min_val);
        b.addFloat("Maximum", "set_max", max_val);
        b.addCombo("Mode", "set_mode", is_log ? 1 : 0, {"lin", "log"});
        b.addBool("Bipolar", "set_bipolar", bipolar);
        b.addBool("Minimal mode", "set_min_mode", min_mode);

        b.section("Appearance");
        themeProperty(b);
        b.addCombo("Style", "set_style", getStyleIndex(),
                   {"arc", "arc_only", "line", "ticks", "dot", "ring", "pie"});
        b.addBool("Hide center body", "set_nobody", no_body);
        b.addBool("Show value", "set_showval", show_value);
        b.addColor("Accent color", "set_accent", c_accent.toHex().c_str());
        b.addColor("Track color", "set_track", c_track.toHex().c_str());

        b.section("Label");
        b.addText("Text", "set_label", label.c_str());
        b.addText("Unit", "set_unit", unit.c_str());
        b.addColor("Color", "set_textcolor", c_text.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        std::string m = method;
        gramsci::StateLock lk(stateMutex());

        // text fields: every word, and empty clears
        if (m == "set_label") { label = gramsci::atomsToText(argc, argv); return; }
        if (m == "set_unit") { unit = gramsci::atomsToText(argc, argv); return; }
        if (argc < 1) return;

        if (m == "set_min") {
            min_val = atom_getfloat(&argv[0]);
            if (max_val <= min_val) max_val = min_val + 1.0f;
            setValue(current_val, false);
        } else if (m == "set_max") {
            max_val = atom_getfloat(&argv[0]);
            if (max_val <= min_val) max_val = min_val + 1.0f;
            setValue(current_val, false);
        } else if (m == "set_mode") {
            if (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) {
                std::string s = argv[0].a_w.w_symbol->s_name;
                is_log = (s == "log" || s == "exponential");
            } else {
                is_log = (static_cast<int>(atom_getfloat(&argv[0])) != 0);
            }
        } else if (m == "set_bipolar") {
            bipolar = (atom_getfloat(&argv[0]) != 0.0f);
        } else if (m == "set_min_mode") {
            min_mode = (atom_getfloat(&argv[0]) != 0.0f);
        } else if (m == "set_style") {
            setStyleFromIndex(static_cast<int>(atom_getfloat(&argv[0])));
        } else if (m == "set_nobody") {
            no_body = (atom_getfloat(&argv[0]) != 0.0f);
        } else if (m == "set_showval") {
            show_value = (atom_getfloat(&argv[0]) != 0.0f);
        } else if (m == "set_accent") {
            if (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) {
                c_accent = gramsci::Color::fromHex(argv[0].a_w.w_symbol->s_name);
            }
        } else if (m == "set_track") {
            if (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) {
                c_track = gramsci::Color::fromHex(argv[0].a_w.w_symbol->s_name);
            }
        } else if (m == "set_textcolor") {
            if (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) {
                c_text = gramsci::Color::fromHex(argv[0].a_w.w_symbol->s_name);
            }
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        std::string sel = s->s_name ? s->s_name : "";

        if (sel == "set" && argc > 0) {
            setValue(atom_getfloat(&argv[0]), false);
        } else if (sel == "range" && argc >= 2) {
            min_val = atom_getfloat(&argv[0]);
            max_val = atom_getfloat(&argv[1]);
            if (max_val <= min_val) max_val = min_val + 1.0f;
            setValue(current_val, false);
        } else if (sel == "default" && argc > 0) {
            default_val = atom_getfloat(&argv[0]);
        } else if (sel == "bipolar" && argc > 0) {
            bipolar = (atom_getfloat(&argv[0]) != 0.0f);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "style" && argc > 0 && argv[0].a_type == A_SYMBOL) {
            style = parseStyle(argv[0].a_w.w_symbol->s_name);
            no_body = (style == KnobStyle::ArcOnly);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "nobody" || sel == "nocenter") {
            no_body = (argc == 0 || atom_getfloat(&argv[0]) != 0.0f);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "body") {
            no_body = (argc > 0 && atom_getfloat(&argv[0]) == 0.0f);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "min" || sel == "compact") {
            min_mode = (argc == 0 || atom_getfloat(&argv[0]) != 0.0f);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "dark" && argc > 0 && argv[0].a_type == A_FLOAT) {
            clearThemeName();
            setTheme(atom_getfloat(&argv[0]) != 0.0f);
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "mode" && argc > 0 && argv[0].a_type == A_SYMBOL) {
            std::string m = argv[0].a_w.w_symbol->s_name;
            min_mode = (m == "min" || m == "compact");
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "label" && argc > 0) {
            if (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) {
                label = argv[0].a_w.w_symbol->s_name;
            } else {
                label = std::to_string(atom_getfloat(&argv[0]));
            }
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "showvalue" || sel == "showval") {
            show_value = (argc == 0 || atom_getfloat(&argv[0]) != 0.0f);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "unit" && argc > 0 && argv[0].a_type == A_SYMBOL) {
            unit = argv[0].a_w.w_symbol->s_name;
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "accent" && argc > 0) {
            c_accent = gramsci::Color::fromParam(argc, argv, c_accent);
            repaint(gramsci::LAYER_MAIN);
        } else if ((sel == "bg" || sel == "bgcolor" || sel == "body") && argc > 0) {
            c_body = gramsci::Color::fromParam(argc, argv, c_body);
            repaint(gramsci::LAYER_MAIN);
        } else if ((sel == "trackcolor" || sel == "track") && argc > 0) {
            c_track = gramsci::Color::fromParam(argc, argv, c_track);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "pointercolor" && argc > 0) {
            c_pointer = gramsci::Color::fromParam(argc, argv, c_pointer);
            repaint(gramsci::LAYER_MAIN);
        } else if ((sel == "color" || sel == "textcolor" || sel == "labelcolor") && argc > 0) {
            c_text = gramsci::Color::fromParam(argc, argv, c_text);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "dialog" || sel == "properties") {
            openPropertiesDialog();
        }
    }
};

extern "C" void setup_gr0x2eknob(void) {
    PxKnob::registerClass("gr.knob");
}
