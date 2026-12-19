/**
 * @file slider.cpp
 * @brief Native C++17 port of ctgui.slider using gramsci.hpp (Zero Lua dependency)
 *
 * Supports:
 *  - Linear ("lin"), Logarithmic ("log"), and Audio Fader dB ("db") transfer curves
 *  - Cached background & track layer (drawBackground) + dynamic handle layer (draw)
 *  - Smooth line interpolation with 30+ easing curves (e.g. [0 500 elastic-out()
 *  - Double-click to jump smoothly to 0 dB (in db mode) or max value
 *  - Color themes (@theme, [theme name(, [; gramsci-theme name(), own light and dark colors (@dark)
 *    and flexible HSB/RGB color flags
 *  - Every attribute has a message and a field in the properties panel
 */

#include "gramsci.hpp"
#include "gr_handle.h"

class PxSlider : public gramsci::Object<PxSlider> {
public:
    static constexpr bool hasLoadbang() { return true; }
    static constexpr bool editsArguments() { return true; }
    // the panel saves the fields in this object's own creation line (argumentLine()), not in #A gr-prop
    static constexpr bool usesArgumentLine() { return true; }
    enum class Mode { Linear, Log, Db };

    bool vertical = true;
    Mode mode = Mode::Linear;
    float min_val = 0.0f;
    float max_val = 1.0f;
    float current_value = 0.0f;
    float initial_value = 0.0f;   // @default: the value at creation
    bool has_default = false;
    float visual_pos = 0.0f; // 0.0 to 1.0
    float handle_size = 10.0f;
    int handle_style = 0;      // see gr_handle.h
    float reset_val = std::nanf("");   // @reset: where a double click goes (unset: @default; without it, 0 dB in db mode, else the minimum)
    int axis_mode = 0;         // 0 flat, 1 wedge that grows with the value, 2 wedge that shrinks
    bool show_value = false;   // a small number beside the handle (below it, or to its right when vertical)
    bool dark = false;
    bool jumping = false; // a double-click ramp is running: ignore the rest of that gesture

    gramsci::Color c_bg;
    gramsci::Color c_slot;
    gramsci::Color c_handle;
    gramsci::Color c_mark;

    // Easing / Line engine
    t_clock* line_clock = nullptr;
    bool line_running = false;
    float line_grain_ms = 20.0f;
    float default_line_ms = 0.0f;
    std::string default_easing = "linear";
    float line_start_val = 0.0f;
    float line_target_val = 0.0f;
    int line_total_ticks = 0;
    int line_current_tick = 0;
    std::string line_easing = "linear";
    float line_p1 = 0.0f, line_p2 = 0.0f;

    double last_click_time = 0.0;

    ~PxSlider() {
        if (line_clock) clock_free(line_clock);
    }

    static float defaultMin(Mode m) { return m == Mode::Db ? -120.0f : 0.0f; }
    static float defaultMax(Mode m) { return m == Mode::Db ? 12.0f : 1.0f; }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark     = isDark;
        c_bg     = Color::fromHSB(0, 0, dark ? 0.25f : 0.90f);
        c_slot   = Color::fromHSB(0, 0, dark ? 0.14f : 0.72f);
        c_handle = dark ? Color::fromHSB(0.58f, 0.65f, 0.95f) : Color::fromHSB(0.58f, 0.70f, 0.55f);
        c_mark   = Color::fromHSB(0, 0, 0.55f);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark     = t.dark();
        c_bg     = t.surface;
        // the slot is thin: a little of the text color keeps it visible
        c_slot   = gramsci::Color::lerp(t.well, t.textDim, 0.2f);
        c_handle = t.slider;
        c_mark   = t.textDim;
    }

    void setup(const gramsci::ArgParser& parser) {
        const bool hasW = parser.hasFlag("width w");
        const bool hasH = parser.hasFlag("height h");
        const bool hasVert = parser.hasFlag("vert vertical");
        const bool hasHoriz = parser.hasFlag("horiz horizontal");
        const bool forceVert = (hasVert && parser.getBool("vert vertical", true))
                            || (!hasVert && hasHoriz && !parser.getBool("horiz horizontal", true));
        const bool forceHoriz = (hasVert && !parser.getBool("vert vertical", true))
                             || (hasHoriz && parser.getBool("horiz horizontal", true));
        const bool horizDefault = forceHoriz || (hasW && !hasH && !forceVert && parser.getFloat("width w", 24.0f) > 24.0f);
        float w = parser.getFloat("width w", horizDefault ? 128.0f : 24.0f);
        float h = parser.getFloat("height h", horizDefault ? 24.0f : 128.0f);
        setResizable(true, 16, 16, false);
        setSize(w, h);

        if (parser.hasFlag("vert vertical")) vertical = parser.getBool("vert vertical", true);
        else if (parser.hasFlag("horiz horizontal")) vertical = !parser.getBool("horiz horizontal", true);
        else vertical = (h >= w);

        std::string m = parser.getString("mode m", "lin");
        if (m == "log" || m == "exponential") mode = Mode::Log;
        else if (m == "db" || m == "dbfader") mode = Mode::Db;
        else mode = Mode::Linear;

        min_val = parser.getFloat("min minimum", defaultMin(mode));
        max_val = parser.getFloat("max maximum", defaultMax(mode));
        has_default = parser.hasFlag("default def");
        initial_value = parser.getFloat("default def", min_val);
        current_value = clampToRange(initial_value);

        show_value = parser.getBool("showvalue shownum", false);
        if (show_value) {
            if (vertical && !hasW) w += valueStrip();
            else if (!vertical && !hasH) h += valueStrip();
            setSize(w, h);
        }
        handle_style = gramsci::handle::parse(parser.getString("handle", "rect"), 0);
        axis_mode = gramsci::handle::parseAxis(parser.getString("axis", "flat"), 0);
        reset_val = parser.getFloat("reset", std::nanf(""));
        setTheme(parser.getBool("dark", false));
        useTheme(parser);
        // explicit colors win over the theme
        c_bg     = colorArg(parser, "bgcolor bg", c_bg);
        c_slot   = colorArg(parser, "slotcolor trackcolor", c_slot);
        c_handle = colorArg(parser, "color handlecolor", c_handle);
        c_mark   = colorArg(parser, "markcolor mark", c_mark);

        setGuiFps(parser.getFloat("guifps fps", 30.0f));
        line_grain_ms = std::max(5.0f, parser.getFloat("linegrain", 20.0f));
        default_line_ms = std::max(0.0f, parser.getFloat("linems", 0.0f));
        default_easing = parser.getText("easing curve reasing", "linear");
        if (default_easing.empty() || default_easing == "line") default_easing = "linear";

        line_clock = clock_new(this, reinterpret_cast<t_method>(&PxSlider::onLineTick));
        createInlets(1);
        createOutlets(1);
        refreshGeometry();
        updateVisualFromValue();
    }

    // Called after every resize: handle thickness follows the cross dimension; dB geometry depends on size
    void onResized(int, int) {
        refreshGeometry();
        updateVisualFromValue();
    }

    static std::string fmtVal(float v) {
        char b[24];
        std::snprintf(b, sizeof b, std::fabs(v) >= 100.0f ? "%.0f" : (std::fabs(v) >= 10.0f ? "%.1f" : "%.2f"), static_cast<double>(v));
        return b;
    }
    // room kept for the number: a strip below the slider, or to its right when vertical
    float valueStrip() const { return show_value ? (vertical ? this->textWidth("-120.0", 7.5f) + 6.0f : 11.0f) : 0.0f; }
    float crossLen() const { return (vertical ? static_cast<float>(width()) : static_cast<float>(height())) - valueStrip(); }

    void refreshGeometry() {
        float cross = crossLen();
        float along = vertical ? static_cast<float>(height()) : static_cast<float>(width());
        // never longer than half of the travel, so that there is always room to move
        handle_size = std::min(std::max(8.0f, cross * 0.42f), along * 0.5f);
        handle_size = gramsci::handle::along(handle_style, handle_size, cross);
    }

    // Layer 0: Static Background and Track Slot (Cached!)
    void drawBackground(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, w, h, 4.0f);

        float handle = handle_size;
        float slotThickness = 4.0f;
        const float cl = crossLen();

        // Track slot
        g.setColor(c_slot);
        if (axis_mode) {
            const float tmax = gramsci::handle::axisMax(cl);
            using gramsci::handle::axisThick;
            if (vertical) gramsci::handle::fillTaper(g, true, h - handle * 0.5f, handle * 0.5f, cl * 0.5f, axisThick(axis_mode, 0.0f, tmax), axisThick(axis_mode, 1.0f, tmax));
            else          gramsci::handle::fillTaper(g, false, handle * 0.5f, w - handle * 0.5f, cl * 0.5f, axisThick(axis_mode, 0.0f, tmax), axisThick(axis_mode, 1.0f, tmax));
        } else if (vertical) {
            float sx = (cl - slotThickness) * 0.5f;
            float sy = handle * 0.5f;
            float sh = h - handle;
            g.fillRoundedRect(sx, sy, slotThickness, sh, slotThickness * 0.5f);
        } else {
            float sx = handle * 0.5f;
            float sy = (cl - slotThickness) * 0.5f;
            float sw = w - handle;
            g.fillRoundedRect(sx, sy, sw, slotThickness, slotThickness * 0.5f);
        }
    }

    // 0 dB reference mark in dB mode: drawn over the track and its fill, under the handle
    void drawZeroMark(gramsci::Graphics& g) {
        if (!dbCurve()) return;
        const float w = static_cast<float>(width()), h = static_cast<float>(height()), cl = crossLen();
        const float handle = handle_size, zeroVis = getZeroVisual();
        g.setColor(c_mark);
        if (vertical) {
            const float yZero = (h - handle * 0.5f) - zeroVis * (h - handle);
            g.drawLine(2.0f, yZero, cl - 2.0f, yZero, 1.5f);
        } else {
            const float xZero = handle * 0.5f + zeroVis * (w - handle);
            g.drawLine(xZero, 2.0f, xZero, cl - 2.0f, 1.5f);
        }
    }

    // Layer 1: Dynamic Fader Handle + Active Fill Bar
    void draw(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());
        float handle = handle_size;
        float slotThickness = 4.0f;
        const float cl = crossLen();

        if (vertical) {
            float trackLen = h - handle;
            float centerY = (h - handle * 0.5f) - visual_pos * trackLen;

            // Active level glow bar in slot
            float sx = (cl - slotThickness) * 0.5f;
            float bottomY = h - handle * 0.5f;
            if (bottomY > centerY) {
                g.setColor(c_handle.withAlpha(0.55f));
                if (axis_mode) {
                    const float tmax = gramsci::handle::axisMax(cl);
                    gramsci::handle::fillTaper(g, true, bottomY, centerY, cl * 0.5f, gramsci::handle::axisThick(axis_mode, 0.0f, tmax), gramsci::handle::axisThick(axis_mode, visual_pos, tmax));
                } else {
                    g.fillRoundedRect(sx, centerY, slotThickness, bottomY - centerY, slotThickness * 0.5f);
                }
            }

            drawZeroMark(g);

            // Handle cap
            gramsci::handle::draw(g, handle_style, cl * 0.5f, centerY, handle, cl - 4.0f, true, c_handle, 3.0f);
            if (show_value) {
                g.setColor(c_handle.withAlpha(0.95f));
                this->drawTextCY(g, fmtVal(current_value), cl + 2.0f, centerY, w - cl - 2.0f, 7.5f);
            }
        } else {
            float trackLen = w - handle;
            float centerX = handle * 0.5f + visual_pos * trackLen;

            float sy = (cl - slotThickness) * 0.5f;
            float leftX = handle * 0.5f;
            if (centerX > leftX) {
                g.setColor(c_handle.withAlpha(0.55f));
                if (axis_mode) {
                    const float tmax = gramsci::handle::axisMax(cl);
                    gramsci::handle::fillTaper(g, false, leftX, centerX, cl * 0.5f, gramsci::handle::axisThick(axis_mode, 0.0f, tmax), gramsci::handle::axisThick(axis_mode, visual_pos, tmax));
                } else {
                    g.fillRoundedRect(leftX, sy, centerX - leftX, slotThickness, slotThickness * 0.5f);
                }
            }

            drawZeroMark(g);

            gramsci::handle::draw(g, handle_style, centerX, cl * 0.5f, handle, cl - 4.0f, false, c_handle, 3.0f);
            if (show_value) {
                const std::string t = fmtVal(current_value);
                const float tw = this->textWidth(t, 7.5f);
                g.setColor(c_handle.withAlpha(0.95f));
                this->drawTextCY(g, t, std::clamp(centerX - tw * 0.5f, 1.0f, std::max(1.0f, w - tw - 1.0f)), cl + (h - cl) * 0.5f, tw + 4.0f, 7.5f);
            }
        }
    }

    float resetTarget() const {
        if (!std::isnan(reset_val)) return clampToRange(reset_val);
        if (has_default) return clampToRange(initial_value);
        return dbCurve() ? clampToRange(0.0f) : min_val;
    }

    // Mouse Interaction
    void mousePressed(float x, float y, int, int mods) {
        double now = clock_getlogicaltime();
        double elapsedMs = clock_gettimesince(last_click_time);
        const bool second = last_click_time > 0.0 && elapsedMs > 0.0 && elapsedMs < 250.0;
        last_click_time = now;

        if ((mods & 4) || second) {
            float target = resetTarget();
            jumping = true;
            startLine(target, 120.0f, default_easing != "linear" ? default_easing : "cubic-out", 0.0f, 0.0f);
            return;
        }
        jumping = false;
        stopLine();
        setValueFromMouse(x, y);
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (!jumping) setValueFromMouse(x, y);
    }

    // Pd Messages
    void onBang(int) {
        outletFloat(0, current_value);
    }

    void onFloat(int, float f) {
        if (default_line_ms > 0.0f) {
            startLine(f, default_line_ms, default_easing, 0.0f, 0.0f);
            return;
        }
        stopLine();
        current_value = clampToRange(f);
        updateVisualFromValue();
        repaint(gramsci::LAYER_MAIN);
        outletFloat(0, current_value);
    }

    void onList(int, int argc, t_atom* argv) {
        if (argc < 1) return;
        if (argv[0].a_type == A_FLOAT) {
            float target = atom_getfloat(&argv[0]);
            float timeMs = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(&argv[1]) : default_line_ms;
            std::string ease = default_easing;
            if (argc >= 3) ease = gramsci::AtomValue::fromAtom(argv[2]).raw;
            float p1 = (argc >= 4 && argv[3].a_type == A_FLOAT) ? atom_getfloat(&argv[3]) : 0.0f;
            float p2 = (argc >= 5 && argv[4].a_type == A_FLOAT) ? atom_getfloat(&argv[4]) : 0.0f;
            startLine(target, timeMs, ease, p1, p2);
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        std::string sel = s ? s->s_name : "";
        if (sel == "set") {
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                stopLine();
                current_value = clampToRange(atom_getfloat(&argv[0]));
                updateVisualFromValue();
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_ALL);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "easing" || sel == "curve" || sel == "reasing") {
            default_easing = gramsci::atomsToText(argc, argv);
            if (default_easing.empty() || default_easing == "line") default_easing = "linear";
            return true;
        }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);

        if (sel == "reset") {
            reset_val = v;
            return true;
        }
        if (sel == "default" || sel == "def") {
            initial_value = v;
            has_default = true;
            return true;
        }
        if (sel == "min") setRange(v, max_val);
        else if (sel == "max") setRange(min_val, v);
        else if (sel == "range") {
            if (argc < 2) return false;
            setRange(v, atom_getfloat(&argv[1]));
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
            else updateVisualFromValue();
        } else if (sel == "vert" || sel == "vertical") {
            const bool on = (v != 0.0f);
            // turn the box too: width and height swap when the orientation changes
            const int w = width(), h = height();
            const bool turn = on != vertical;
            vertical = on;
            if (turn) setSize(static_cast<float>(h), static_cast<float>(w));
            refreshGeometry();
            updateVisualFromValue();
        } else if (sel == "handle") {
            handle_style = gramsci::handle::choose(argc, argv, handle_style);
            refreshGeometry();
            updateVisualFromValue();
        } else if (sel == "axis") {
            axis_mode = gramsci::handle::chooseAxis(argc, argv, axis_mode);
            refreshGeometry();
            updateVisualFromValue();
        } else if (sel == "showvalue" || sel == "shownum") {
            // the number gets room of its own: the object grows, the slider keeps its size
            const float before = valueStrip();
            show_value = (v != 0.0f);
            const float delta = valueStrip() - before;
            if (delta != 0.0f && !restoringState())
                setSize(static_cast<float>(width()) + (vertical ? delta : 0.0f), static_cast<float>(height()) + (vertical ? 0.0f : delta));
            refreshGeometry();
            updateVisualFromValue();
        } else if (sel == "linems") default_line_ms = std::max(0.0f, v);
        else if (sel == "linegrain") line_grain_ms = std::max(5.0f, v);
        else if (sel == "guifps" || sel == "fps") setGuiFps(v);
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

    void saveState(StateWriter& w) { w.msg("set", {current_value}); }
    void presetOutput() { outletFloat(0, current_value); }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addCombo("Mode", "mode", static_cast<int>(mode), {"lin", "log", "db"});
        b.addFloat("Minimum", "min", min_val);
        b.addFloat("Maximum", "max", max_val);
        b.addFloat("Initial value", "default", initial_value);
        b.addFloat("Reset value (double click)", "reset", resetTarget());
        b.addBool("Vertical", "vert", vertical);
        b.addBool("Show value", "showvalue", show_value);
        b.addCombo("Handle style", "handle", handle_style, gramsci::handle::names());
        b.addCombo("Axis shape", "axis", axis_mode, gramsci::handle::axisNames());

        b.section("Ramp");
        b.addFloat("Ramp time (ms)", "linems", default_line_ms, 0.0f, 1000000.0f);
        b.addText("Easing", "easing", default_easing.c_str());
        b.addFloat("Step (ms)", "linegrain", line_grain_ms, 5.0f, 1000.0f);
        b.addFloat("Redraw rate (fps)", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Track", "slotcolor", c_slot.toHex().c_str());
        b.addColor("Handle", "color", c_handle.toHex().c_str());
        b.addColor("0 dB mark", "markcolor", c_mark.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

private:
    // min may be larger than max (inverted slider)
    float clampToRange(float v) const {
        return std::clamp(v, std::min(min_val, max_val), std::max(min_val, max_val));
    }

    // The dB fader curve needs a range going from below 0 dB up to 0 dB or more; other ranges are linear
    bool dbCurve() const { return mode == Mode::Db && min_val < 0.0f && max_val >= 0.0f; }

    void setRange(float lo, float hi) {
        min_val = lo;
        max_val = hi;
        stopLine();
        current_value = clampToRange(current_value);
        updateVisualFromValue();
    }

    float getZeroVisual() const {
        if (max_val <= 0.0f) return 1.0f; // 0 dB is the end of the travel
        float dim = vertical ? static_cast<float>(height()) : static_cast<float>(width());
        float vuZeroPx = 0.85f * (dim - 2.0f);
        float trackLen = dim - handle_size;
        if (trackLen <= 0.0f) return 0.85f;
        return std::clamp((vuZeroPx - handle_size * 0.5f) / trackLen, 0.1f, 0.9f);
    }

    float valueToVisual(float val) const {
        val = clampToRange(val);
        if (mode == Mode::Log) {
            if (val <= 0.0f) return 0.0f;
            float minLog = std::log(std::max(0.0001f, min_val));
            float maxLog = std::log(std::max(0.0001f, max_val));
            if (std::fabs(maxLog - minLog) < 1e-9f) return 0.0f;
            return std::clamp((std::log(val) - minLog) / (maxLog - minLog), 0.0f, 1.0f);
        } else if (dbCurve()) {
            float zeroVis = getZeroVisual();
            if (val <= 0.0f) {
                float lin = std::clamp((val - min_val) / (0.0f - min_val), 0.0f, 1.0f);
                if (lin < 0.5f) return (0.2f * zeroVis) * (lin / 0.5f);
                if (lin < 0.833f) return (0.2f * zeroVis) + 0.3f * zeroVis * ((lin - 0.5f) / (0.833f - 0.5f));
                return (0.5f * zeroVis) + 0.5f * zeroVis * ((lin - 0.833f) / (1.0f - 0.833f));
            } else {
                return zeroVis + (1.0f - zeroVis) * (val / std::max(0.001f, max_val));
            }
        }
        if (max_val == min_val) return 0.0f;
        return (val - min_val) / (max_val - min_val);
    }

    float visualToValue(float vis) const {
        vis = std::clamp(vis, 0.0f, 1.0f);
        if (mode == Mode::Log) {
            float minLog = std::log(std::max(0.0001f, min_val));
            float maxLog = std::log(std::max(0.0001f, max_val));
            return clampToRange(std::exp(minLog + vis * (maxLog - minLog)));
        } else if (dbCurve()) {
            float zeroVis = getZeroVisual();
            if (vis <= zeroVis) {
                float lin = 0.0f;
                if (vis < 0.2f * zeroVis) lin = 0.5f * (vis / (0.2f * zeroVis));
                else if (vis < 0.5f * zeroVis) lin = 0.5f + 0.333f * ((vis - 0.2f * zeroVis) / (0.3f * zeroVis));
                else lin = 0.833f + 0.167f * ((vis - 0.5f * zeroVis) / (0.5f * zeroVis));
                return min_val + lin * (0.0f - min_val);
            } else {
                float t = (vis - zeroVis) / (1.0f - zeroVis);
                return t * max_val;
            }
        }
        return min_val + vis * (max_val - min_val);
    }

    void updateVisualFromValue() {
        visual_pos = valueToVisual(current_value);
    }

    // The center of the handle follows the pointer
    void setValueFromMouse(float x, float y) {
        float dim = vertical ? static_cast<float>(height()) : static_cast<float>(width());
        float along = vertical ? (dim - y) : x;
        float trackLen = std::max(1.0f, dim - handle_size);
        visual_pos = std::clamp((along - handle_size * 0.5f) / trackLen, 0.0f, 1.0f);
        current_value = visualToValue(visual_pos);
        repaint(gramsci::LAYER_MAIN);
        outletFloat(0, current_value);
    }

    void stopLine() {
        if (line_running) {
            clock_unset(line_clock);
            line_running = false;
        }
    }

    void startLine(float target, float timeMs, const std::string& easing, float p1, float p2) {
        stopLine();
        target = clampToRange(target);
        if (timeMs <= 0.0f) {
            current_value = target;
            updateVisualFromValue();
            repaint(gramsci::LAYER_MAIN);
            outletFloat(0, current_value);
            return;
        }
        line_start_val = current_value;
        line_target_val = target;
        line_total_ticks = std::max(1, static_cast<int>(std::ceil(timeMs / line_grain_ms)));
        line_current_tick = 0;
        line_easing = easing;
        line_p1 = p1;
        line_p2 = p2;
        line_running = true;
        clock_delay(line_clock, line_grain_ms);
    }

    static void onLineTick(PxSlider* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->line_running) return;
        self->line_current_tick++;
        float t = std::clamp(static_cast<float>(self->line_current_tick) / static_cast<float>(self->line_total_ticks), 0.0f, 1.0f);
        float eased = gramsci::Easing::evaluate(t, self->line_easing, self->line_p1, self->line_p2);
        self->current_value = self->clampToRange(self->line_start_val +
                                                 (self->line_target_val - self->line_start_val) * eased);

        bool done = (self->line_current_tick >= self->line_total_ticks);
        if (done) self->current_value = self->line_target_val;

        // schedule before sending: a patch may start or stop a ramp from the outlet
        if (done) self->line_running = false;
        else clock_delay(self->line_clock, self->line_grain_ms);

        self->updateVisualFromValue();
        self->repaint(gramsci::LAYER_MAIN);
        self->outletFloat(0, self->current_value);
    }
};

extern "C" void setup_gr0x2eslider(void) {
    PxSlider::registerClass("gr.slider");
}
