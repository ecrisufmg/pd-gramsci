/**
 * @file rslider.cpp
 * @brief gr.rslider - range slider (two handles) with linear / log / dB modes (C++17, gramsci.hpp)
 *
 * Inlets (default): 0 = low value, 1 = high value.   @pos: + 2 = low position, 3 = high position.
 * @route: single inlet/outlet; messages "lo", "hi", "lopos", "hipos" in and out.
 * Outlets (default): 0 = low, 1 = high [, 2 = list(lowpos highpos) with @posoutput].
 * @pos: 2 = low position, 3 = high position. Outlets fire from left to right, as in ctgui.rslider.
 *
 * Messages (any inlet 0): lo|low v [ms easing p1 p2], hi|high v [...], lopos|lowpos, hipos|highpos,
 *   pos v [...], set v, min, max, range, mode, vert, valin, guifps, datafps, linems, linegrain,
 *   easing|curve|reasing, theme, dark, bgcolor, slotcolor, color, markcolor, properties.
 * Color themes: @theme, [theme name( and [; gramsci-theme name( (gr_theme.h).
 * Dragging the bar between the handles moves both; double-click on a handle goes to its end
 * (0 dB for the high handle in dB mode).
 */

#include "gramsci.hpp"
#include "gr_handle.h"

class GrRSlider : public gramsci::Object<GrRSlider> {
public:
    static constexpr bool hasLoadbang() { return true; }
    // its graphical interface can be turned off to edit the arguments (right-click > Open)
    static constexpr bool editsArguments() { return true; }
    enum class Mode { Linear, Log, Db };
    enum Which { LOW = 0, HIGH = 1 };

    struct Line {
        t_clock* clk = nullptr;
        bool running = false;
        float start = 0.0f, target = 0.0f;
        int total = 1, tick = 0;
        std::string easing = "linear";
        float p1 = 0.0f, p2 = 0.0f;
    };

    bool vertical = false;
    Mode mode = Mode::Linear;
    float min_val = 0.0f, max_val = 1.0f;
    float val[2] = {0.0f, 0.0f};
    float vis[2] = {0.0f, 0.0f};

    bool route_mode = false, pos_output = false, pos_mode = false;
    bool dark = false;

    gramsci::Color c_bg, c_slot, c_handle, c_mark;

    // input position range (ctin = 0..127, ctin2 = 0..255, bendin = 0..16383, valin a b)
    float v_in_min = 0.0f, v_in_max = 1.0f;

    // line engine
    Line line[2];
    float line_grain = 20.0f;
    float default_line_ms = 0.0f;
    std::string default_easing = "linear";

    // output rate limit
    float data_fps = 0.0f;
    t_clock* data_clock = nullptr;
    bool data_clock_running = false;
    bool data_pending = false;

    // mouse
    bool dragging = false;
    int handle_style = 0;      // see gr_handle.h
    float reset_lo = std::nanf(""), reset_hi = std::nanf("");   // @reset: where a double click sends each handle (unset: @low/@high; without them the ends, 0 dB for a db high)
    float default_lo = std::nanf(""), default_hi = std::nanf("");   // @low, @high, when given
    int axis_mode = 0;         // 0 flat, 1 wedge that grows with the value, 2 wedge that shrinks
    bool show_value = false;   // a small number under each handle (to its right when vertical)
    enum class GripMode { Never = 0, Hover = 1, Always = 2 };
    GripMode grip_mode = GripMode::Hover; // central grip: never, hover (default), always
    bool hovered = false;
    float grip_alpha = 0.0f;
    float grip_target = 0.0f;
    t_clock* hover_clock = nullptr;
    t_clock* fade_clock = nullptr;
    enum class Drag { None, Low, High, Both, Either } drag_target = Drag::None;
    float drag_start_vis = 0.0f, drag_start_low = 0.0f, drag_start_high = 0.0f;
    float press_vis = 0.0f;
    double last_click_time = 0.0;

    ~GrRSlider() {
        for (auto& l : line) if (l.clk) clock_free(l.clk);
        if (data_clock) clock_free(data_clock);
        if (hover_clock) clock_free(hover_clock);
        if (fade_clock) clock_free(fade_clock);
    }

    // ------------------------------------------------------------------ setup
    static float defaultMin(Mode m) { return m == Mode::Db ? -120.0f : 0.0f; }
    static float defaultMax(Mode m) { return m == Mode::Db ? 12.0f : 1.0f; }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark     = isDark;
        c_bg     = Color::fromHSB(0, 0, dark ? 0.35f : 0.90f);
        c_slot   = Color::fromHSB(0, 0, dark ? 0.20f : 0.70f);
        c_handle = Color::fromHSB(0, 0, dark ? 0.75f : 0.45f);
        c_mark   = Color::fromHSB(0, 0, 0.60f);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark     = t.dark();
        c_bg     = t.surface;
        // the slot is thin: a little of the text color keeps it visible
        c_slot   = gramsci::Color::lerp(t.well, t.textDim, 0.2f);
        c_handle = t.slider;
        c_mark   = t.textDim;
    }

    void setup(const gramsci::ArgParser& p) {
        const bool hasW = p.hasFlag("width w");
        const bool hasH = p.hasFlag("height h");
        const bool forceVert = p.hasFlag("vert vertical") && p.getBool("vert vertical", true);
        const bool forceHoriz = p.hasFlag("horiz horizontal") && p.getBool("horiz horizontal", true);
        float w = p.getFloat("width w", (forceVert || (hasH && !hasW && !forceHoriz && p.getFloat("height h", 20.0f) > 20.0f)) ? 20.0f : 130.0f);
        float h = p.getFloat("height h", (forceVert && !hasH) ? 130.0f : 20.0f);
        setResizable(true, 16, 16, false);
        setSize(w, h);

        if (p.hasFlag("vert vertical")) vertical = p.getBool("vert vertical", true);
        else if (p.hasFlag("horiz horizontal")) vertical = !p.getBool("horiz horizontal", true);
        else vertical = !(w > h);

        show_value = p.getBool("showvalue shownum", false);
        if (show_value) {
            if (vertical && !hasW) w += valueStrip();
            else if (!vertical && !hasH) h += valueStrip();
            setSize(w, h);
        }
        grip_mode = parseGripMode(p.getString("grip", "hover"), GripMode::Hover);
        grip_alpha = (grip_mode == GripMode::Always) ? 1.0f : 0.0f;
        grip_target = grip_alpha;
        handle_style = gramsci::handle::parse(p.getString("handle", "rect"), 0);
        axis_mode = gramsci::handle::parseAxis(p.getString("axis", "flat"), 0);
        {
            const std::vector<float> r = p.getFloatList("reset");
            if (r.size() >= 1) reset_lo = r[0];
            if (r.size() >= 2) reset_hi = r[1];
        }
        std::string m = p.getString("mode m", "lin");
        mode = (m == "log" || m == "exponential") ? Mode::Log
             : (m == "db" || m == "dbfader") ? Mode::Db : Mode::Linear;

        min_val = p.getFloat("min minimum", defaultMin(mode));
        max_val = p.getFloat("max maximum", defaultMax(mode));
        if (min_val > max_val) std::swap(min_val, max_val);

        route_mode = p.hasFlag("route");
        pos_output = p.hasFlag("posoutput");
        pos_mode = p.hasFlag("pos");

        float def = (mode == Mode::Db) ? min_val : 0.0f;
        val[LOW]  = std::clamp(p.getFloat("low lo", def), min_val, max_val);
        val[HIGH] = std::clamp(p.getFloat("high hi", def), min_val, max_val);
        if (val[HIGH] < val[LOW]) val[HIGH] = val[LOW];
        if (p.hasFlag("low lo")) default_lo = val[LOW];
        if (p.hasFlag("high hi")) default_hi = val[HIGH];

        setTheme(p.getBool("dark", false));
        useTheme(p);
        // explicit colors win over the theme
        c_bg     = colorArg(p, "bgcolor bg", c_bg);
        c_slot   = colorArg(p, "slotcolor trackcolor", c_slot);
        c_handle = colorArg(p, "color handlecolor", c_handle);
        c_mark   = colorArg(p, "markcolor mark", c_mark);

        float gfps = p.getFloat("guifps guishutter fps shutter", 20.0f);
        setGuiFps(gfps > 0 ? gfps : 20.0f);
        data_fps = std::max(0.0f, p.getFloat("datafps datashutter", 0.0f));
        line_grain = std::max(1.0f, p.getFloat("linegrain", 20.0f));
        default_line_ms = std::max(0.0f, p.getFloat("linems", 0.0f));
        default_easing = easingName(p.getText("reasing curve easing", "linear"));

        if (p.hasFlag("ctin"))   { v_in_min = 0; v_in_max = 127; }
        if (p.hasFlag("ctin2"))  { v_in_min = 0; v_in_max = 255; }
        if (p.hasFlag("bendin")) { v_in_min = 0; v_in_max = 16383; }
        auto vin = p.getFloatList("valin");
        if (vin.size() >= 2) { v_in_min = vin[0]; v_in_max = vin[1]; }

        line[LOW].clk  = clock_new(this, reinterpret_cast<t_method>(&GrRSlider::tickLow));
        line[HIGH].clk = clock_new(this, reinterpret_cast<t_method>(&GrRSlider::tickHigh));
        data_clock = clock_new(this, reinterpret_cast<t_method>(&GrRSlider::onDataTick));
        hover_clock = clock_new(this, reinterpret_cast<t_method>(&GrRSlider::onHoverTimeout));
        fade_clock = clock_new(this, reinterpret_cast<t_method>(&GrRSlider::onFadeTick));

        if (route_mode)      { createInlets(1); createOutlets(1); }
        else if (pos_mode)   { createInlets(4); createOutlets(4); }
        else                 { createInlets(2); createOutlets(pos_output ? 3 : 2); }

        updateVisual();
    }

    void onResized(int, int) { updateVisual(); }

    static GripMode parseGripMode(const std::string& s, GripMode fallback) {
        if (s == "0" || s == "never" || s == "off" || s == "none") return GripMode::Never;
        if (s == "1" || s == "hover" || s == "auto") return GripMode::Hover;
        if (s == "2" || s == "always" || s == "on") return GripMode::Always;
        return fallback;
    }
    static void onFadeTick(GrRSlider* self) {
        const float step = (self->grip_target > self->grip_alpha) ? 0.22f : 0.16f;
        if (std::fabs(self->grip_target - self->grip_alpha) <= step) {
            self->grip_alpha = self->grip_target;
            self->repaint();
            return;
        }
        self->grip_alpha += (self->grip_target > self->grip_alpha) ? step : -step;
        self->repaint();
        if (self->fade_clock) clock_delay(self->fade_clock, 25.0);
    }
    static void onHoverTimeout(GrRSlider* self) {
        if (!self->dragging && self->hovered) {
            self->hovered = false;
            if (self->grip_mode == GripMode::Hover) {
                self->grip_target = 0.0f;
                if (self->fade_clock) clock_delay(self->fade_clock, 25.0);
            }
        }
    }
    void bumpHover() {
        if (grip_mode != GripMode::Hover) return;
        const bool was = hovered;
        hovered = true;
        if (hover_clock) clock_delay(hover_clock, 900.0);
        if (!was || grip_target < 1.0f) {
            grip_target = 1.0f;
            if (fade_clock) clock_delay(fade_clock, 0.0);
        }
    }

    // ---------------------------------------------------------------- drawing
    static std::string fmtVal(float v) {
        char b[24];
        std::snprintf(b, sizeof b, std::fabs(v) >= 100.0f ? "%.0f" : (std::fabs(v) >= 10.0f ? "%.1f" : "%.2f"), static_cast<double>(v));
        return b;
    }
    // room kept for the numbers: a strip below, or to the right when vertical
    float valueStrip() const { return show_value ? (vertical ? this->textWidth("-120.0", 7.5f) + 6.0f : 11.0f) : 0.0f; }
    float crossLen() const { return (vertical ? static_cast<float>(width()) : static_cast<float>(height())) - valueStrip(); }
    // thickness of a handle along the travel: a thin rectangle...
    float handleSize() const {
        float along = vertical ? static_cast<float>(height()) : static_cast<float>(width());
        // ...never longer than 20 % of the travel, so that the two handles have room to move
        return std::min(gramsci::handle::along(handle_style, std::clamp(crossLen() * 0.3f, 4.0f, 7.0f), crossLen()), along * 0.2f);
    }
    // length of a handle across the travel: a little more than the track
    float handleLen() const { return std::max(6.0f, crossLen() - 4.0f); }

    // A small grip just off the bar between the handles: drag it to move the whole range. It is drawn a
    // little to the side of the track, so it neither hides the handles nor looks like a third value.
    struct Box { float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f; };
    Box gripBox() const {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        const float hs = handleSize();
        const float vmin = std::min(vis[LOW], vis[HIGH]), vmax = std::max(vis[LOW], vis[HIGH]);
        Box b;
        if (vertical) {
            const float track = h - hs;
            const float yLow = (h - hs) - vmin * track, yHigh = (h - hs) - vmax * track;
            const float mid = hs * 0.5f + (yLow + yHigh) * 0.5f;
            b.w = 6.0f;
            b.h = std::clamp(hs * 0.9f, 10.0f, 18.0f);
            b.x = crossLen() * 0.5f - b.w * 0.5f;
            b.y = std::clamp(mid - b.h * 0.5f, 1.0f, std::max(1.0f, h - b.h - 1.0f));
        } else {
            const float track = w - hs;
            const float xLow = vmin * track, xHigh = vmax * track;
            const float mid = hs * 0.5f + (xLow + xHigh) * 0.5f;
            b.w = std::clamp(hs * 0.9f, 10.0f, 18.0f);
            b.h = 6.0f;
            b.x = std::clamp(mid - b.w * 0.5f, 1.0f, std::max(1.0f, w - b.w - 1.0f));
            b.y = crossLen() * 0.5f - b.h * 0.5f;
        }
        return b;
    }
    bool gripHit(float x, float y) const {
        const Box b = gripBox();
        return x >= b.x - 3.0f && x <= b.x + b.w + 3.0f && y >= b.y - 3.0f && y <= b.y + b.h + 3.0f;
    }
    void drawGrip(gramsci::Graphics& g) const {
        if (grip_alpha <= 0.01f) return;
        const Box b = gripBox();
        g.setColor(c_handle.withAlpha(grip_alpha));
        g.fillRoundedRect(b.x, b.y, b.w, b.h, 1.5f);
        g.setColor(c_bg.withAlpha(0.8f * grip_alpha));
        if (vertical) {
            const float cy = b.y + b.h * 0.5f;
            for (int k = -1; k <= 1; ++k) g.fillRect(b.x + 1.5f, cy + k * 2.5f - 0.5f, b.w - 3.0f, 1.0f);
        } else {
            const float cx = b.x + b.w * 0.5f;
            for (int k = -1; k <= 1; ++k) g.fillRect(cx + k * 3.0f - 0.5f, b.y + 1.5f, 1.0f, b.h - 3.0f);
        }
    }

    void drawBackground(gramsci::Graphics& g) {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRect(0, 0, w, h);
        g.setColor(c_slot);
        const float cl = crossLen();
        const float hs0 = handleSize();
        if (axis_mode) {
            const float tmax = gramsci::handle::axisMax(cl);
            using gramsci::handle::axisThick;
            if (vertical) gramsci::handle::fillTaper(g, true, h - hs0 * 0.5f, hs0 * 0.5f, cl * 0.5f, axisThick(axis_mode, 0.0f, tmax), axisThick(axis_mode, 1.0f, tmax));
            else          gramsci::handle::fillTaper(g, false, hs0 * 0.5f, w - hs0 * 0.5f, cl * 0.5f, axisThick(axis_mode, 0.0f, tmax), axisThick(axis_mode, 1.0f, tmax));
        } else if (vertical) g.fillRoundedRect((cl - 4.0f) * 0.5f, hs0 * 0.5f, 4.0f, std::max(2.0f, h - hs0), 2.0f);
        else          g.fillRoundedRect(hs0 * 0.5f, (cl - 4.0f) * 0.5f, std::max(2.0f, w - hs0), 4.0f, 2.0f);
    }

    // 0 dB reference mark: over the track and the range bar, under the handles
    void drawZeroMark(gramsci::Graphics& g) {
        if (!dbCurve()) return;
        const float w = static_cast<float>(width()), h = static_cast<float>(height()), cl = crossLen();
        const float z = valueToVisual(0.0f), hs = handleSize();
        g.setColor(c_mark);
        if (vertical) g.fillRect(2.0f, (h - hs * 0.5f) - z * (h - hs), cl - 4.0f, 1.0f);
        else          g.fillRect(hs * 0.5f + z * (w - hs), 2.0f, 1.0f, cl - 4.0f);
    }

    // two numbers on one line: keep them apart when the handles are close
    static void spread(float& a, float& b, float size) {
        const float d = b - a;
        if (d >= size) return;
        const float push = (size - d) * 0.5f;
        a -= push;
        b += push;
    }

    void draw(gramsci::Graphics& g) {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        const float hs = handleSize(), hl = handleLen(), cl = crossLen();
        const float thick = std::clamp(cl * 0.22f, 3.0f, 5.0f);
        const float tmaxAxis = gramsci::handle::axisMax(cl);
        const float vmin = std::min(vis[LOW], vis[HIGH]);
        const float vmax = std::max(vis[LOW], vis[HIGH]);
        gramsci::Color bar = darker(c_handle, 0.7f);
        const std::string tlo = show_value ? fmtVal(val[LOW]) : std::string(), thi = show_value ? fmtVal(val[HIGH]) : std::string();
        g.setColor(c_handle);

        if (vertical) {
            float track = h - hs;
            float yLow = (h - hs) - vmin * track;
            float yHigh = (h - hs) - vmax * track;
            float cx = cl * 0.5f;
            g.setColor(bar);
            if (axis_mode) gramsci::handle::fillTaper(g, true, yLow + hs * 0.5f, yHigh + hs * 0.5f, cx, gramsci::handle::axisThick(axis_mode, vmin, tmaxAxis), gramsci::handle::axisThick(axis_mode, vmax, tmaxAxis));
            else g.fillRect(cx - thick * 0.5f, yHigh + hs * 0.5f, thick, yLow - yHigh);
            drawZeroMark(g);
            g.setColor(c_handle);
            gramsci::handle::draw(g, handle_style, cx, yLow + hs * 0.5f, hs, hl, true, c_handle, 1.5f, -1);
            gramsci::handle::draw(g, handle_style, cx, yHigh + hs * 0.5f, hs, hl, true, c_handle, 1.5f, 1);
            if (show_value) {
                float cyHigh = yHigh + hs * 0.5f, cyLow = yLow + hs * 0.5f;
                spread(cyHigh, cyLow, 9.0f);
                g.setColor(c_handle.withAlpha(0.95f));
                this->drawTextCY(g, vis[HIGH] >= vis[LOW] ? thi : tlo, cl + 2.0f, cyHigh, w - cl - 2.0f, 7.5f);
                this->drawTextCY(g, vis[HIGH] >= vis[LOW] ? tlo : thi, cl + 2.0f, cyLow, w - cl - 2.0f, 7.5f);
            }
        } else {
            float track = w - hs;
            float xLow = vmin * track, xHigh = vmax * track;
            float cy = cl * 0.5f;
            g.setColor(bar);
            if (axis_mode) gramsci::handle::fillTaper(g, false, xLow + hs * 0.5f, xHigh + hs * 0.5f, cy, gramsci::handle::axisThick(axis_mode, vmin, tmaxAxis), gramsci::handle::axisThick(axis_mode, vmax, tmaxAxis));
            else g.fillRect(xLow + hs * 0.5f, cy - thick * 0.5f, xHigh - xLow, thick);
            drawZeroMark(g);
            g.setColor(c_handle);
            gramsci::handle::draw(g, handle_style, xLow + hs * 0.5f, cy, hs, hl, false, c_handle, 1.5f, -1);
            gramsci::handle::draw(g, handle_style, xHigh + hs * 0.5f, cy, hs, hl, false, c_handle, 1.5f, 1);
            if (show_value) {
                const std::string& a = vis[LOW] <= vis[HIGH] ? tlo : thi;
                const std::string& b2 = vis[LOW] <= vis[HIGH] ? thi : tlo;
                const float wa = this->textWidth(a, 7.5f), wb = this->textWidth(b2, 7.5f);
                float ca = xLow + hs * 0.5f, cb = xHigh + hs * 0.5f;
                spread(ca, cb, (wa + wb) * 0.5f + 3.0f);
                const float ty = cl + (h - cl) * 0.5f;
                g.setColor(c_handle.withAlpha(0.95f));
                this->drawTextCY(g, a, std::clamp(ca - wa * 0.5f, 1.0f, std::max(1.0f, w - wa - 1.0f)), ty, wa + 4.0f, 7.5f);
                this->drawTextCY(g, b2, std::clamp(cb - wb * 0.5f, 1.0f, std::max(1.0f, w - wb - 1.0f)), ty, wb + 4.0f, 7.5f);
            }
        }
        drawGrip(g);
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        stopLine(LOW);
        stopLine(HIGH);
        dragging = true;
        bumpHover();
        float v = mouseVis(x, y);
        // at least half a handle, so that a click on a handle never grabs the bar
        const float margin = std::max(0.05f, handleSize() * 0.5f / travel());
        // Same selection-window shortcuts as gr.buf~ and gr.playlist~: Shift, or Alt/Option (bit 4 in PlugData).
        const bool moveMod = (mods & 1) != 0 || (mods & (isPlugDataBackend() ? 4 : 2)) != 0;

        const bool spanOpen = (vis[HIGH] - vis[LOW]) > margin * 2.2f;
        // The grip (when visible and handles have room), or Shift/Alt/Option inside the range: move both.
        if ((spanOpen && grip_alpha > 0.1f && gripHit(x, y)) || (moveMod && v > vis[LOW] && v < vis[HIGH])) {
            drag_target = Drag::Both;
            drag_start_vis = v;
            drag_start_low = vis[LOW];
            drag_start_high = vis[HIGH];
            return;
        }

        if (v > vis[LOW] + margin && v < vis[HIGH] - margin) {
            drag_target = Drag::Both;
            drag_start_vis = v;
            drag_start_low = vis[LOW];
            drag_start_high = vis[HIGH];
            return;
        }

        const float mid = (vis[LOW] + vis[HIGH]) * 0.5f;
        const float outerPad = margin * 1.4f;
        if (v < vis[LOW] || (v <= mid && v >= vis[LOW] - outerPad && (vis[HIGH] - vis[LOW]) <= margin * 2.2f))
            drag_target = Drag::Low;
        else if (v > vis[HIGH] || (v > mid && v <= vis[HIGH] + outerPad && (vis[HIGH] - vis[LOW]) <= margin * 2.2f))
            drag_target = Drag::High;
        else
            drag_target = (std::fabs(v - vis[LOW]) < std::fabs(v - vis[HIGH])) ? Drag::Low : Drag::High;

        double now = clock_getlogicaltime();
        double elapsedMs = clock_gettimesince(last_click_time);
        const bool second = last_click_time > 0.0 && elapsedMs > 0.0 && elapsedMs < 250.0;
        last_click_time = now;
        if ((mods & 4) || second) {
            if (drag_target == Drag::High) startLine(HIGH, resetHigh(), 20.0f, default_easing, 0, 0);
            else                            startLine(LOW, resetLow(), 20.0f, default_easing, 0, 0);
            last_click_time = 0.0;
            dragging = false;
            drag_target = Drag::None;
            return;
        }
        // handles on top of each other: the direction of the drag chooses which one moves
        if (vis[HIGH] - vis[LOW] < 1e-4f && std::fabs(v - vis[LOW]) <= margin) {
            drag_target = Drag::Either;
            press_vis = v;
            outputValue();
            return;
        }
        setFromMouse(x, y);
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (dragging) {
            bumpHover();
            setFromMouse(x, y);
        }
    }

    void mouseMoved(float x, float y, int) {
        if (x < 0.0f || y < 0.0f || x > static_cast<float>(width()) || y > static_cast<float>(height())) {
            if (hovered && grip_mode == GripMode::Hover) {
                hovered = false;
                grip_target = 0.0f;
                if (fade_clock) clock_delay(fade_clock, 0.0);
            }
            return;
        }
        bumpHover();
    }

    void mouseReleased(float, float, int) {
        dragging = false;
        drag_target = Drag::None;
        bumpHover();
    }

    float resetLow() const {
        const float v = !std::isnan(reset_lo) ? reset_lo : !std::isnan(default_lo) ? default_lo : min_val;
        return std::clamp(v, min_val, max_val);
    }
    float resetHigh() const {
        const float v = !std::isnan(reset_hi) ? reset_hi : !std::isnan(default_hi) ? default_hi : dbCurve() ? 0.0f : max_val;
        return std::clamp(v, min_val, max_val);
    }

    // --------------------------------------------------------------- messages
    void onBang(int) { outputValue(); }

    void onFloat(int, float f) {
        if (route_mode) return;
        startLine(LOW, f, default_line_ms, default_easing, 0, 0);
    }

    void onList(int, int argc, t_atom* argv) {
        if (route_mode || argc < 1) return;
        if (argv[0].a_type == A_FLOAT) lineCommand(LOW, false, argc, argv);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "lo" || sel == "low")            lineCommand(LOW, false, argc, argv);
        else if (sel == "hi" || sel == "high")      lineCommand(HIGH, false, argc, argv);
        else if (sel == "lopos" || sel == "lowpos") lineCommand(LOW, true, argc, argv);
        else if (sel == "hipos" || sel == "highpos") lineCommand(HIGH, true, argc, argv);
        else if (sel == "pos")  { if (!route_mode) lineCommand(LOW, true, argc, argv); }
        else if (sel == "set")  { if (!route_mode && argc >= 1) setSilent(LOW, atom_getfloat(&argv[0]), false); }
        else if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "easing" || sel == "curve" || sel == "reasing") {
            default_easing = easingName(gramsci::atomsToText(argc, argv));
            return true;
        }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);

        if (sel == "min") setRange(v, std::max(v, max_val));
        else if (sel == "max") setRange(std::min(v, min_val), v);
        else if (sel == "range") {
            if (argc < 2) return false;
            const float hi = atom_getfloat(&argv[1]);
            setRange(std::min(v, hi), std::max(v, hi));
        } else if (sel == "mode") {
            const std::string name = gramsci::AtomValue::fromAtom(argv[0]).raw;
            int idx = static_cast<int>(mode);
            if (name == "exponential") idx = 1;
            else if (name == "dbfader") idx = 2;
            else idx = gramsci::choiceIndex(argc, argv, {"lin", "log", "db"}, idx);
            const Mode next = static_cast<Mode>(idx);
            // a range left at the defaults of the old mode follows the new mode
            const bool untouched = (min_val == defaultMin(mode) && max_val == defaultMax(mode));
            mode = next;
            if (untouched) setRange(defaultMin(mode), defaultMax(mode));
            else updateVisual();
        } else if (sel == "vert" || sel == "vertical") {
            const bool on = (v != 0.0f);
            // turn the box too: width and height swap when the orientation changes
            const int w = width(), h = height();
            const bool turn = on != vertical;
            vertical = on;
            if (turn) setSize(static_cast<float>(h), static_cast<float>(w));
            updateVisual();
        } else if (sel == "valin") {
            if (argc < 2) return false;
            v_in_min = v;
            v_in_max = atom_getfloat(&argv[1]);
        } else if (sel == "showvalue" || sel == "shownum") {
            const float before = valueStrip();
            show_value = (v != 0.0f);
            const float delta = valueStrip() - before;
            if (delta != 0.0f && !restoringState())
                setSize(static_cast<float>(width()) + (vertical ? delta : 0.0f), static_cast<float>(height()) + (vertical ? 0.0f : delta));
            updateVisual();
        } else if (sel == "grip") {
            if (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol)
                grip_mode = parseGripMode(argv[0].a_w.w_symbol->s_name, grip_mode);
            else {
                const int iv = static_cast<int>(std::round(v));
                grip_mode = (iv == 0) ? GripMode::Never : (iv == 2 ? GripMode::Always : GripMode::Hover);
            }
            hovered = false;
            grip_alpha = (grip_mode == GripMode::Always) ? 1.0f : 0.0f;
            grip_target = grip_alpha;
            updateVisual();
        } else if (sel == "handle") {
            handle_style = gramsci::handle::choose(argc, argv, handle_style);
            updateVisual();
        } else if (sel == "reset" || sel == "resetlow" || sel == "resethigh") {
            if (sel == "reset") {
                reset_lo = v;
                if (argc > 1) reset_hi = atom_getfloat(&argv[1]);
            } else if (sel == "resetlow") reset_lo = v;
            else reset_hi = v;
        } else if (sel == "axis") {
            axis_mode = gramsci::handle::chooseAxis(argc, argv, axis_mode);
            updateVisual();
        } else if (sel == "valinmin") v_in_min = v;
        else if (sel == "valinmax") v_in_max = v;
        else if (sel == "guifps" || sel == "guishutter" || sel == "fps" || sel == "shutter") {
            if (v > 0.0f) setGuiFps(v);
        } else if (sel == "datafps" || sel == "datashutter") data_fps = std::max(0.0f, v);
        else if (sel == "linems") default_line_ms = std::max(0.0f, v);
        else if (sel == "linegrain") line_grain = std::max(1.0f, v);
        else if (sel == "dark") {
            clearThemeName();
            setTheme(v != 0.0f);
        }
        else if (sel == "bgcolor" || sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "slotcolor" || sel == "trackcolor") c_slot = Color::fromParam(argc, argv, c_slot);
        else if (sel == "color" || sel == "handlecolor") c_handle = Color::fromParam(argc, argv, c_handle);
        else if (sel == "markcolor" || sel == "mark") c_mark = Color::fromParam(argc, argv, c_mark);
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) { w.msg("values", {val[LOW], val[HIGH]}); }
    void restoreState(const char* sel, int argc, t_atom* argv) {
        if (std::string(sel) != "values" || argc < 2) return;
        const float a = std::clamp(atom_getfloat(&argv[0]), min_val, max_val);
        const float b = std::clamp(atom_getfloat(&argv[1]), min_val, max_val);
        stopLine(LOW);
        stopLine(HIGH);
        val[LOW] = std::min(a, b);
        val[HIGH] = std::max(a, b);
        updateVisual();
    }
    void presetOutput() {
        data_pending = false;      // the recalled values go out now, whatever the output rate
        emit();
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addCombo("Mode", "mode", static_cast<int>(mode), {"lin", "log", "db"});
        b.addFloat("Minimum", "min", min_val);
        b.addFloat("Maximum", "max", max_val);
        b.addFloat("Reset low (double click)", "resetlow", resetLow());
        b.addFloat("Reset high (double click)", "resethigh", resetHigh());
        b.addBool("Vertical", "vert", vertical);
        b.addBool("Show values", "showvalue", show_value);
        b.addCombo("Central grip", "grip", static_cast<int>(grip_mode), {"never", "hover", "always"});
        b.addCombo("Handle style", "handle", handle_style, gramsci::handle::names());
        b.addCombo("Axis shape", "axis", axis_mode, gramsci::handle::axisNames());

        b.section("Ramp and rates");
        b.addFloat("Ramp time (ms)", "linems", default_line_ms, 0.0f, 1000000.0f);
        b.addText("Easing", "easing", default_easing.c_str());
        b.addFloat("Step (ms)", "linegrain", line_grain, 1.0f, 1000.0f);
        b.addFloat("Output limit (per s)", "datafps", data_fps, 0.0f, 1000.0f);
        b.addFloat("Redraw rate (fps)", "guifps", guiFps(), 1.0f, 120.0f);
        b.addFloat("Position input min", "valinmin", v_in_min);
        b.addFloat("Position input max", "valinmax", v_in_max);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Track", "slotcolor", c_slot.toHex().c_str());
        b.addColor("Handles", "color", c_handle.toHex().c_str());
        b.addColor("0 dB mark", "markcolor", c_mark.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    // inlets 1..3
    void onInlet(int idx, t_symbol* s, int argc, t_atom* argv) {
        if (route_mode) return;
        const std::string sel = s ? s->s_name : "";
        const Which which = (idx == 1 || idx == 3) ? HIGH : LOW;
        const bool posInlet = (idx >= 2);
        if (posInlet && !pos_mode) return;

        if (sel == "float" || sel == "list") {
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                if (sel == "float") lineCommand(which, posInlet, 1, argv, true);
                else lineCommand(which, posInlet, argc, argv);
            }
        } else if (sel == "pos" && idx == 1) {
            lineCommand(HIGH, true, argc, argv);
        } else if (sel == "set") {
            if (argc >= 1) setSilent(which, atom_getfloat(&argv[0]), posInlet);
        }
    }

private:
    // ------------------------------------------------------------- transfer
    // The dB fader curve needs a range going from below 0 dB up to 0 dB or more; other ranges are linear
    bool dbCurve() const { return mode == Mode::Db && min_val < 0.0f && max_val >= 0.0f; }

    void setRange(float lo, float hi) {
        min_val = lo;
        max_val = hi;
        stopLine(LOW);
        stopLine(HIGH);
        val[LOW] = std::clamp(val[LOW], min_val, max_val);
        val[HIGH] = std::clamp(val[HIGH], val[LOW], max_val);
        updateVisual();
    }

    // length of the handle travel in pixels
    float travel() const {
        float dim = vertical ? static_cast<float>(height()) : static_cast<float>(width());
        return std::max(1.0f, dim - handleSize());
    }

    float zeroVisual() const {
        if (max_val <= 0.0f) return 1.0f; // 0 dB is the end of the travel
        float dim = vertical ? static_cast<float>(height()) : static_cast<float>(width());
        float hs = handleSize();
        float zeroPx = 0.85f * (dim - 2.0f);
        float track = dim - hs;
        if (track <= 0.0f) return 0.85f;
        return std::clamp((zeroPx - hs * 0.5f) / track, 0.1f, 0.9f);
    }

    float valueToVisual(float v) const {
        v = std::clamp(v, min_val, max_val);
        if (mode == Mode::Log) {
            if (v <= 0.0f) return 0.0f;
            float a = std::log(std::max(0.0001f, min_val)), b = std::log(std::max(0.0001f, max_val));
            if (b - a < 1e-9f) return 0.0f;
            return std::clamp((std::log(v) - a) / (b - a), 0.0f, 1.0f);
        }
        if (!dbCurve()) return (v - min_val) / std::max(1e-12f, max_val - min_val);
        float z = zeroVisual();
        if (v <= 0.0f) {
            float lin = std::clamp((v - min_val) / (0.0f - min_val), 0.0f, 1.0f);
            if (lin < 0.5f) return (0.2f * z) * (lin / 0.5f);
            if (lin < 0.833f) return 0.2f * z + 0.3f * z * ((lin - 0.5f) / (0.833f - 0.5f));
            return 0.5f * z + 0.5f * z * ((lin - 0.833f) / (1.0f - 0.833f));
        }
        return z + (1.0f - z) * (v / std::max(0.001f, max_val));
    }

    float visualToValue(float t) const {
        t = std::clamp(t, 0.0f, 1.0f);
        if (mode == Mode::Log) {
            float a = std::log(std::max(0.0001f, min_val)), b = std::log(std::max(0.0001f, max_val));
            return std::clamp(std::exp(a + t * (b - a)), min_val, max_val);
        }
        if (!dbCurve()) return min_val + t * (max_val - min_val);
        float z = zeroVisual();
        if (t <= z) {
            float lin;
            if (t < 0.2f * z) lin = 0.5f * (t / (0.2f * z));
            else if (t < 0.5f * z) lin = 0.5f + 0.333f * ((t - 0.2f * z) / (0.3f * z));
            else lin = 0.833f + 0.167f * ((t - 0.5f * z) / (0.5f * z));
            return min_val + lin * (0.0f - min_val);
        }
        return ((t - z) / (1.0f - z)) * max_val;
    }

    void updateVisual() {
        vis[LOW] = valueToVisual(val[LOW]);
        vis[HIGH] = valueToVisual(val[HIGH]);
    }

    float normalizeInput(float f) const {
        if (v_in_max == v_in_min) return 0.0f;
        return std::clamp((f - v_in_min) / (v_in_max - v_in_min), 0.0f, 1.0f);
    }

    // ---------------------------------------------------------------- helpers
    static gramsci::Color darker(const gramsci::Color& c, float k) {
        return gramsci::Color(static_cast<uint8_t>(c.r * k), static_cast<uint8_t>(c.g * k),
                              static_cast<uint8_t>(c.b * k), c.a);
    }

    static std::string atomText(const t_atom& a) {
        if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%g", static_cast<double>(a.a_w.w_float));
        return buf;
    }

    static std::string easingName(const std::string& n) {
        return (n == "line" || n.empty()) ? "linear" : n;
    }

    // handle position under the pointer: the center of a handle follows the mouse
    float mouseVis(float x, float y) const {
        float along = vertical ? static_cast<float>(height()) - y : x;
        return std::clamp((along - handleSize() * 0.5f) / travel(), 0.0f, 1.0f);
    }

    void applyValue(Which w, float v) {
        if (w == LOW) val[LOW] = std::min(v, val[HIGH]);
        else          val[HIGH] = std::max(v, val[LOW]);
    }

    void setFromMouse(float x, float y) {
        float v = mouseVis(x, y);
        if (drag_target == Drag::Either) {
            if (v == press_vis) return;
            drag_target = (v < press_vis) ? Drag::Low : Drag::High;
        }
        if (drag_target == Drag::Low) {
            applyValue(LOW, visualToValue(v));
            updateVisual();
        } else if (drag_target == Drag::High) {
            applyValue(HIGH, visualToValue(v));
            updateVisual();
        } else if (drag_target == Drag::Both) {
            float delta = v - drag_start_vis;
            if (drag_start_low + delta < 0.0f) delta = -drag_start_low;
            else if (drag_start_high + delta > 1.0f) delta = 1.0f - drag_start_high;
            vis[LOW] = drag_start_low + delta;
            vis[HIGH] = drag_start_high + delta;
            val[LOW] = visualToValue(vis[LOW]);
            val[HIGH] = visualToValue(vis[HIGH]);
        }
        outputValue();
        repaint(gramsci::LAYER_MAIN);
    }

    // "<target> [ms] [easing] [p1] [p2]"; positions are normalized through valin
    void lineCommand(Which which, bool isPos, int argc, t_atom* argv, bool = false) {
        if (argc < 1 || argv[0].a_type != A_FLOAT) return;
        float target = atom_getfloat(&argv[0]);
        float ms = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(&argv[1]) : default_line_ms;
        std::string e = (argc >= 3) ? easingName(atomText(argv[2])) : default_easing;
        float p1 = (argc >= 4 && argv[3].a_type == A_FLOAT) ? atom_getfloat(&argv[3]) : 0.0f;
        float p2 = (argc >= 5 && argv[4].a_type == A_FLOAT) ? atom_getfloat(&argv[4]) : 0.0f;
        if (isPos) target = visualToValue(normalizeInput(target));
        startLine(which, target, ms, e, p1, p2);
    }

    void setSilent(Which which, float f, bool isPos) {
        stopLine(which);
        if (isPos) f = visualToValue(normalizeInput(f));
        applyValue(which, std::clamp(f, min_val, max_val));
        updateVisual();
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------ line engine
    void stopLine(Which w) {
        if (line[w].running) {
            clock_unset(line[w].clk);
            line[w].running = false;
        }
    }

    void startLine(Which w, float target, float ms, const std::string& easing, float p1, float p2) {
        stopLine(w);
        target = std::clamp(target, min_val, max_val);
        if (ms <= 0.0f) {
            applyValue(w, target);
            updateVisual();
            repaint(gramsci::LAYER_MAIN);
            outputValue();
            return;
        }
        Line& l = line[w];
        l.start = val[w];
        l.target = target;
        l.total = std::max(1, static_cast<int>(std::ceil(ms / line_grain)));
        l.tick = 0;
        l.easing = easing;
        l.p1 = p1;
        l.p2 = p2;
        l.running = true;
        clock_delay(l.clk, line_grain);
    }

    void tick(Which w) {
        Line& l = line[w];
        if (!l.running) return;
        l.tick++;
        float t = std::min(1.0f, static_cast<float>(l.tick) / static_cast<float>(l.total));
        float e = gramsci::Easing::evaluate(t, l.easing, l.p1, l.p2);
        applyValue(w, std::clamp(l.start + (l.target - l.start) * e, min_val, max_val));
        updateVisual();
        repaint(gramsci::LAYER_MAIN);
        // schedule before sending: a patch may start or stop a ramp from an outlet
        if (l.tick >= l.total) l.running = false;
        else clock_delay(l.clk, line_grain);
        outputValue();
    }

    static void tickLow(GrRSlider* self)  { gramsci::StateLock lk(self->stateMutex()); self->tick(LOW); }
    static void tickHigh(GrRSlider* self) { gramsci::StateLock lk(self->stateMutex()); self->tick(HIGH); }

    // ----------------------------------------------------------------- output
    void emit() {
        if (route_mode) {
            sendPair("lo", val[LOW]);
            sendPair("hi", val[HIGH]);
            sendPair("lopos", vis[LOW]);
            sendPair("hipos", vis[HIGH]);
            return;
        }
        outletFloat(0, val[LOW]);
        outletFloat(1, val[HIGH]);
        if (pos_mode) {
            outletFloat(2, vis[LOW]);
            outletFloat(3, vis[HIGH]);
        } else if (pos_output) {
            t_atom a[2];
            SETFLOAT(&a[0], vis[LOW]);
            SETFLOAT(&a[1], vis[HIGH]);
            outletList(2, 2, a);
        }
    }

    void sendPair(const char* name, float v) {
        t_atom a;
        SETFLOAT(&a, v);
        outletAnything(0, gensym(name), 1, &a);
    }

    void outputValue() {
        if (data_fps > 0.0f) {
            if (data_clock_running) { data_pending = true; return; }
            data_clock_running = true;
            clock_delay(data_clock, 1000.0 / static_cast<double>(data_fps));
            emit();
        } else {
            emit();
        }
    }

    static void onDataTick(GrRSlider* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->data_clock_running = false;
        if (self->data_pending) {
            self->data_pending = false;
            self->outputValue();
        }
    }
};

extern "C" void setup_gr0x2erslider(void) {
    GrRSlider::registerClass("gr.rslider");
}
