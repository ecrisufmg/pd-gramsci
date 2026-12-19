/**
 * @file gain_tilde.cpp
 * @brief gr.gain~ (alias gr.g~) - one or more gain faders for mono or multichannel signals
 *
 * One fader by default. Each fader starts at 0 dB, in a dB range from -60 (silence) to +12, with an
 * audio-app fader law (0 dB near 78 % of the travel and more room around it), its VU, a value ruler and,
 * optionally, the current value at the end of the ruler. A float ramps to the value in @linems (20 ms,
 * linear by default); @linems 0 jumps.
 *
 * Faders and routing:
 *   [gr.gain~] or [gr.gain~ @faders 1]  one signal inlet and one signal outlet.
 *   [gr.gain~ @faders 4]                four signal inlets and four signal outlets (each inlet may be mono or
 *                                       a multichannel cable, and its outlet keeps those channels).
 *   [gr.gain~ @faders 4 @mc 1]          one multichannel inlet and one multichannel outlet; channel n goes
 *                                       through fader n. Channels beyond @faders pass unchanged.
 * The last outlet is the control outlet: one float for a single fader, or "gain <index> <value>" per fader.
 *
 * Messages: <value> (one fader; with several, every fader), list <value> <ms> [easing p1 p2], set <value>,
 *   gain <index> <value> [ms [easing p1 p2]], all <value> [ms], bang, min, max, range, mode <lin|midi|log|db>,
 *   vert, knob, vu, showval <ruler|val|off>, linems, linegrain, easing|curve, guifps, theme, dark, colors,
 *   properties. @faders and @mc are creation arguments.
 *
 * The value display: @showval ruler (default) draws the dB ruler beside the axis; val also shows the
 * current value below the minimum (vertical) or to the right of the maximum (horizontal); off hides both.
 *
 * Orientation: vertical by default; @horiz 1, @vert 0 or a box wider than tall (@width alone counts when it
 * exceeds the default height) make it horizontal, with the faders stacked, the VU below each one and the
 * ruler below the last. The vert message turns the box, keeping the length and the thickness of the faders.
 *
 * Knob view: @knob 1 (message knob 0|1) draws one rotary knob per fader instead, with the same values and fader
 * law, the VU as an outer ring, scale marks inside the arc and, with @showval val, the value below. The knobs
 * form a row, or a column with @horiz 1 / vert 0. They are dragged up/down or left/right (Shift: fine).
 */

#include "gramsci.hpp"
#include "gr_handle.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

class GrGainTilde : public gramsci::Object<GrGainTilde> {
public:
    static constexpr bool editsArguments() { return true; }
    static constexpr bool usesArgumentLine() { return true; }
    static constexpr int kMaxFaders = 64;
    static constexpr float kVuW = 5.0f;          // thinner than the first version
    static constexpr float kRulerW = 28.0f;
    static constexpr float kRulerH = 14.0f;
    static constexpr float kValueRow = 14.0f;
    static constexpr float kValueCol = 28.0f;
    static constexpr float kKnobRow = 12.0f;     // value under a knob
    static constexpr float kArcStart = 2.35619449f, kArcSpan = 4.71238898f;   // 270 degrees, open at the bottom

    enum class Mode { Linear, Log, Db, Midi };
    enum class Show { Off, Ruler, Val };

    bool vertical = true;
    bool knob = false;         // rotary view; vertical then means a row, as with the faders
    int drag_lane_ = -1;
    Mode mode = Mode::Db;
    Show show = Show::Ruler;
    float min_val = -60.0f, max_val = 12.0f;
    int nfaders = 1;
    bool mc = false;
    bool vu = true;
    bool dark = false;
    float handle_size = 12.0f;
    int handle_style = 0;      // see gr_handle.h

    std::vector<float> value_, visual_, gain_lin_, gain_target_;
    std::vector<float> vu_db_;
    std::array<std::atomic<float>, kMaxFaders> peak_block{};

    gramsci::Color c_bg, c_slot, c_handle, c_mark, c_text, c_vu, c_warn, c_hot, c_clip;

    // control ramp, one lane at a time
    struct Ramp {
        bool active = false;      // audio ramp running
        bool animate = false;     // fader/control line running
        int total = 0, left = 0;
        int line_total = 0, line_left = 0;
        float from = 1.0f, to = 1.0f;           // audio gain (linear)
        float line_from = 0.0f, line_to = 0.0f; // fader value (dB or raw)

        std::vector<float> curve;
    };
    std::vector<Ramp> ramps_;
    t_clock* line_clock = nullptr;
    bool line_running = false;
    float line_grain_ms = 20.0f;
    float default_line_ms = 20.0f;
    std::string default_easing = "linear";
    double last_click_time = 0.0;

    // DSP
    float sr = 48000.0f;
    int block = 64;
    std::vector<const t_sample*> in_;
    std::vector<t_sample*> out_;
    std::vector<int> in_ch_;
    int mc_ch_ = 1;
    std::vector<std::vector<float>> gain_buf_;
    std::vector<std::vector<float>> out_buf_;   // one scratch per lane: Pd may reuse input buffers for outputs
    t_clock* vu_clock = nullptr;
    double vu_time = 0.0;

    ~GrGainTilde() {
        if (line_clock) clock_free(line_clock);
        if (vu_clock) clock_free(vu_clock);
    }

    static float defaultMin(Mode m) { return m == Mode::Db ? -60.0f : 0.0f; }
    static float defaultMax(Mode m) { return m == Mode::Db ? 12.0f : 1.0f; }
    int ctrlOut() const { return mc ? 1 : nfaders; }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        if (dark) {
            c_bg = Color(30, 34, 44, 255);
            c_slot = Color(55, 62, 78, 255);
            c_handle = Color(245, 195, 60, 255);
            c_mark = Color(150, 160, 180, 180);
            c_text = Color(235, 238, 245, 255);
            c_vu = Color(60, 200, 105, 255);
            c_warn = Color(225, 215, 60, 255);
            c_hot = Color(245, 145, 40, 255);
            c_clip = Color(235, 50, 55, 255);
        } else {
            c_bg = Color(240, 242, 246, 255);
            c_slot = Color(195, 200, 210, 255);
            c_handle = Color(230, 160, 30, 255);
            c_mark = Color(80, 90, 110, 160);
            c_text = Color(40, 45, 55, 255);
            c_vu = Color(60, 200, 105, 255);
            c_warn = Color(210, 190, 40, 255);
            c_hot = Color(230, 130, 30, 255);
            c_clip = Color(220, 50, 60, 255);
        }
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.surface;
        c_slot = t.well;
        c_handle = t.slider;
        c_mark = t.textDim;
        c_text = t.text;
        c_vu = t.vu;
        c_warn = t.pause;
        c_hot = gramsci::Color(245, 145, 40, 255);
        c_clip = t.rec;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        nfaders = std::clamp(static_cast<int>(std::lround(p.getFloat("faders channels count n", 1.0f))), 1, kMaxFaders);
        mc = p.getBool("mc", false);
        vu = p.getBool("vu", true);

        const std::string sv = p.getText("showval showvalue readout", "ruler");
        show = (sv == "off" || sv == "none" || sv == "0") ? Show::Off
             : (sv == "val" || sv == "value" || sv == "2") ? Show::Val : Show::Ruler;

        std::string m = p.getString("mode m", "db");
        if (m == "log" || m == "exponential") mode = Mode::Log;
        else if (m == "db" || m == "dbfader") mode = Mode::Db;
        else if (m == "midi") mode = Mode::Midi;
        else mode = Mode::Linear;

        min_val = p.getFloat("min minimum", defaultMin(mode));
        max_val = p.getFloat("max maximum", defaultMax(mode));
        if (min_val > max_val) std::swap(min_val, max_val);

        value_.assign(static_cast<size_t>(nfaders), mode == Mode::Db ? 0.0f : min_val);
        for (int i = 0; i < nfaders; ++i)
            value_[static_cast<size_t>(i)] = std::clamp(
                p.getPositionalFloat(i, mode == Mode::Db ? 0.0f : min_val), min_val, max_val);
        visual_.assign(static_cast<size_t>(nfaders), 0.0f);
        gain_lin_.assign(static_cast<size_t>(nfaders), 1.0f);
        gain_target_.assign(static_cast<size_t>(nfaders), 1.0f);
        vu_db_.assign(static_cast<size_t>(nfaders), -200.0f);
        ramps_.assign(static_cast<size_t>(nfaders), Ramp{});
        for (auto& pk : peak_block) pk.store(0.0f);

        float w = p.getFloat("width w", 0.0f), h = p.getFloat("height h", 0.0f);
        const bool explicit_v = p.hasFlag("vert vertical");
        const bool explicit_h = p.hasFlag("horiz horizontal");
        if (explicit_v) vertical = p.getBool("vert vertical", true);
        else if (explicit_h) vertical = !p.getBool("horiz horizontal", true);
        else if (w > 0.0f && h > 0.0f) vertical = h >= w;

        knob = p.getBool("knob", false);
        if (knob && !explicit_v && !explicit_h) vertical = !(w > 0.0f && h > 0.0f) || w >= h;

        const float lane = vu ? 28.0f : 22.0f;
        // a width alone turns the box when it is larger than the default height and than the vertical bank
        if (knob) {
            if (w <= 0.0f) w = knobCell() * static_cast<float>(vertical ? nfaders : 1);
            if (h <= 0.0f) h = knobCell() * static_cast<float>(vertical ? 1 : nfaders) + valueRow();
        } else if (!explicit_v && !explicit_h && h <= 0.0f && w > 0.0f)
            vertical = w <= std::max(140.0f, static_cast<float>(nfaders) * lane + kRulerW + 6.0f);
        else if (!explicit_v && !explicit_h && !(w > 0.0f && h > 0.0f)) vertical = true;
        const float ruler = show == Show::Off ? 0.0f : (vertical ? kRulerW : kRulerH);
        if (w <= 0.0f)
            w = vertical ? static_cast<float>(nfaders) * lane + ruler + 6.0f
                         : 180.0f + (show == Show::Val ? kValueCol : 0.0f);
        if (h <= 0.0f)
            h = vertical ? 140.0f + (show == Show::Val ? kValueRow : 0.0f)
                         : static_cast<float>(nfaders) * lane + ruler + 6.0f;

        setResizable(true, 24, 24, false);
        setSize(w, h);

        setTheme(p.getBool("dark", false));
        useTheme(p);
        c_bg = colorArg(p, "bgcolor bg", c_bg);
        c_slot = colorArg(p, "slotcolor trackcolor", c_slot);
        c_handle = colorArg(p, "color handlecolor", c_handle);
        handle_style = gramsci::handle::parse(p.getString("handle", "rect"), 0);
        c_mark = colorArg(p, "markcolor mark", c_mark);

        setGuiFps(std::max(1.0f, p.getFloat("guifps fps", 30.0f)));
        line_grain_ms = std::max(1.0f, p.getFloat("linegrain", 20.0f));
        default_line_ms = std::max(0.0f, p.getFloat("linems", 20.0f));
        default_easing = p.getText("easing curve reasing", "linear");
        if (default_easing.empty() || default_easing == "line") default_easing = "linear";

        // signal inlets, signal outlets, then the control outlet
        const int nin = mc ? 1 : nfaders;
        createDspOutlets(mc ? 1 : nfaders, 1);
        for (int i = 1; i < nin; ++i) inlet_new(&hdr.pd, &hdr.pd.ob_pd, &s_signal, &s_signal);
        hdr.siginlets = nin;
        hdr.inlets = nin;

        line_clock = clock_new(this, reinterpret_cast<t_method>(&GrGainTilde::onLineTick));
        vu_clock = clock_new(this, reinterpret_cast<t_method>(&GrGainTilde::onVuTick));
        vu_time = clock_getlogicaltime();

        refreshGeometry();
        for (int i = 0; i < nfaders; ++i) {
            updateVisual(i);
            gain_lin_[static_cast<size_t>(i)] = gain_target_[static_cast<size_t>(i)] = linearFromValue(value_[static_cast<size_t>(i)]);
        }
        clock_delay(vu_clock, 50.0);
    }

    void onResized(int, int) {
        refreshGeometry();
        for (int i = 0; i < nfaders; ++i) updateVisual(i);
    }

    // ------------------------------------------------------------------ layout helpers
    float rulerSpace() const { return knob || show == Show::Off ? 0.0f : (vertical ? kRulerW : kRulerH); }
    float valueRow() const { return show != Show::Val ? 0.0f : knob ? kKnobRow : vertical ? kValueRow : 0.0f; }
    float valueCol() const { return !knob && !vertical && show == Show::Val ? kValueCol : 0.0f; }

    // ------------------------------------------------------------------ knob layout
    float knobCell() const { return vu ? 60.0f : 52.0f; }   // default size of one knob
    int knobCols() const { return vertical ? nfaders : 1; }
    int knobRows() const { return vertical ? 1 : nfaders; }
    void knobBox(int i, float& cx, float& cy, float& r) const {
        const float cw = static_cast<float>(width()) / static_cast<float>(knobCols());
        const float ch = static_cast<float>(height()) / static_cast<float>(knobRows());
        const float dial = std::max(8.0f, ch - valueRow());
        cx = cw * (static_cast<float>(vertical ? i : 0) + 0.5f);
        cy = ch * static_cast<float>(vertical ? 0 : i) + dial * 0.5f;
        r = std::max(8.0f, std::min(cw, dial) * 0.5f - 2.0f);
    }
    // radius and width of the value arc; the VU ring stays outside it
    void knobArc(float r, float& ar, float& aw) const {
        aw = std::max(2.5f, r * 0.15f);
        ar = std::max(4.0f, r - (vu ? 4.5f : 0.0f) - aw * 0.5f);
    }
    static float knobAngle(float vis) { return kArcStart + kArcSpan * std::clamp(vis, 0.0f, 1.0f); }
    static void strokeArc(gramsci::Graphics& g, float cx, float cy, float r, float a0, float a1, float lw) {
        if (a1 - a0 < 0.005f) return;
        gramsci::Path arc;
        const int steps = std::max(3, static_cast<int>((a1 - a0) * r / 2.0f));
        for (int k = 0; k <= steps; ++k) {
            const float a = a0 + (a1 - a0) * static_cast<float>(k) / static_cast<float>(steps);
            const float x = cx + std::cos(a) * r, y = cy + std::sin(a) * r;
            if (k == 0) arc.moveTo(x, y);
            else arc.lineTo(x, y);
        }
        g.strokePath(arc, lw);
    }
    float laneArea() const {
        const float area = vertical ? width() - rulerSpace() : height() - rulerSpace();
        return std::max(static_cast<float>(nfaders) * 14.0f, area);
    }
    float laneSize() const { return std::max(14.0f, laneArea() / static_cast<float>(nfaders)); }
    float laneStart(int i) const { return 2.0f + static_cast<float>(i) * laneSize(); }

    float trackTop() const { return handle_size * 0.5f; }
    float trackBottom() const { return std::max(trackTop() + 1.0f, static_cast<float>(height()) - valueRow() - handle_size * 0.5f); }
    float trackLeft() const { return handle_size * 0.5f; }
    float trackRight() const {
        return std::max(trackLeft() + 1.0f, static_cast<float>(width()) - valueCol() - handle_size * 0.5f);
    }
    float travel() const { return vertical ? trackBottom() - trackTop() : trackRight() - trackLeft(); }
    float crossForLane() const { return std::max(8.0f, laneSize() - (vu ? kVuW + 2.0f : 2.0f)); }

    void refreshGeometry() {
        const float cross = crossForLane();
        const float along = vertical ? height() : width();
        handle_size = std::clamp(cross * 0.45f, 8.0f, std::max(8.0f, along * 0.45f));
        handle_size = gramsci::handle::along(handle_style, handle_size, cross);
    }

    // room of one lane: track and wide handle
    void laneBox(int i, float& x, float& y, float& w, float& h) const {
        const float ls = laneSize();
        if (vertical) {
            const float usable = std::max(8.0f, ls - (vu ? kVuW + 2.0f : 2.0f));
            x = laneStart(i) + std::max(1.0f, (usable - handle_size) * 0.5f);
            y = trackTop();
            w = handle_size;
            h = std::max(1.0f, trackBottom() - trackTop());
        } else {
            const float usable = std::max(8.0f, ls - (vu ? kVuW + 2.0f : 2.0f));
            x = trackLeft();
            y = laneStart(i) + std::max(1.0f, (usable - handle_size) * 0.5f);
            w = std::max(1.0f, trackRight() - trackLeft());
            h = handle_size;
        }
    }

    float vuX(int i) const { return laneStart(i) + laneSize() - kVuW - 1.0f; }
    float vuY(int i) const { return laneStart(i) + laneSize() - kVuW - 1.0f; }

    float valueY(float v) const {
        if (max_val == min_val) return trackTop();
        return trackTop() + travel() * (1.0f - valueToVisual(v));
    }
    float valueX(float v) const {
        if (max_val == min_val) return trackLeft();
        return trackLeft() + travel() * valueToVisual(v);
    }
    // ------------------------------------------------------------------ value text and law
    std::string valueText(float v) const {
        char b[32];
        if (mode == Mode::Db) {
            if (v <= min_val + 0.0001f) return "-inf";
            if (std::fabs(v) < 0.5f) return "0";
            std::snprintf(b, sizeof b, "%+.0f", static_cast<double>(v));
            return b;
        }
        if (std::fabs(v - std::round(v)) < 1e-4f)
            std::snprintf(b, sizeof b, "%.0f", static_cast<double>(v));
        else
            std::snprintf(b, sizeof b, "%.3g", static_cast<double>(v));
        return b;
    }

    std::string rulerText(float v) const {
        char b[32];
        if (mode == Mode::Db) {
            if (std::fabs(v) < 0.5f) return "0";
            std::snprintf(b, sizeof b, "%+.0f", static_cast<double>(v));
        } else if (std::fabs(v - std::round(v)) < 1e-4f) {
            std::snprintf(b, sizeof b, "%.0f", static_cast<double>(v));
        } else {
            std::snprintf(b, sizeof b, "%.3g", static_cast<double>(v));
        }
        return b;
    }

    // Audio-app fader law: the same shape as the gr.dac~ faders, tabulated over the normalized value so
    // any @min/@max keeps the shape. 0 dB is at 78 % of the default -60..+12 travel.
    static float faderPos(float u) {
        static constexpr float uu[] = {0.0f, 12.0f / 72.0f, 24.0f / 72.0f, 36.0f / 72.0f,
                                       48.0f / 72.0f, 54.0f / 72.0f, 60.0f / 72.0f, 66.0f / 72.0f, 1.0f};
        static constexpr float at[] = {0.0f, 0.08f, 0.18f, 0.32f, 0.52f, 0.65f, 0.78f, 0.89f, 1.0f};
        u = std::clamp(u, 0.0f, 1.0f);
        for (int i = 1; i < 9; ++i)
            if (u <= uu[i]) return at[i - 1] + (at[i] - at[i - 1]) * (u - uu[i - 1]) / (uu[i] - uu[i - 1]);
        return 1.0f;
    }
    static float faderValue(float pos) {
        static constexpr float uu[] = {0.0f, 12.0f / 72.0f, 24.0f / 72.0f, 36.0f / 72.0f,
                                       48.0f / 72.0f, 54.0f / 72.0f, 60.0f / 72.0f, 66.0f / 72.0f, 1.0f};
        static constexpr float at[] = {0.0f, 0.08f, 0.18f, 0.32f, 0.52f, 0.65f, 0.78f, 0.89f, 1.0f};
        pos = std::clamp(pos, 0.0f, 1.0f);
        for (int i = 1; i < 9; ++i)
            if (pos <= at[i]) return uu[i - 1] + (uu[i] - uu[i - 1]) * (pos - at[i - 1]) / (at[i] - at[i - 1]);
        return 1.0f;
    }

    float clampToRange(float v) const { return std::clamp(v, std::min(min_val, max_val), std::max(min_val, max_val)); }
    bool dbCurve() const { return mode == Mode::Db && min_val < 0.0f && max_val >= 0.0f; }

    float valueToVisual(float val) const {
        val = clampToRange(val);
        if (mode == Mode::Log) {
            if (val <= 0.0f) return 0.0f;
            const float a = std::log(std::max(0.0001f, min_val));
            const float b = std::log(std::max(0.0001f, max_val));
            if (std::fabs(b - a) < 1e-9f) return 0.0f;
            return std::clamp((std::log(val) - a) / (b - a), 0.0f, 1.0f);
        }
        if (max_val == min_val) return 0.0f;
        if (mode == Mode::Db) return faderPos((val - min_val) / (max_val - min_val));
        return (val - min_val) / (max_val - min_val);
    }
    float visualToValue(float vis) const {
        vis = std::clamp(vis, 0.0f, 1.0f);
        if (mode == Mode::Log) {
            const float a = std::log(std::max(0.0001f, min_val));
            const float b = std::log(std::max(0.0001f, max_val));
            return clampToRange(std::exp(a + vis * (b - a)));
        }
        if (mode == Mode::Db) return clampToRange(min_val + faderValue(vis) * (max_val - min_val));
        return min_val + vis * (max_val - min_val);
    }
    void updateVisual(int i) { visual_[static_cast<size_t>(i)] = valueToVisual(value_[static_cast<size_t>(i)]); }

    float linearFromValue(float val) const {
        if (mode == Mode::Db) {
            if (val <= -120.0f || val <= min_val) return 0.0f;
            return std::pow(10.0f, val / 20.0f);
        }
        return std::max(0.0f, val);
    }

    // ------------------------------------------------------------------ drawing
    void drawBackground(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 4.0f);
        if (knob) { drawKnobBackground(g); return; }

        for (int i = 0; i < nfaders; ++i) {
            float tx, ty, tw, th;
            laneBox(i, tx, ty, tw, th);
            g.setColor(c_slot);
            g.fillRoundedRect(tx, ty, tw, th, std::max(2.0f, std::min(tw, th) * 0.5f));
            if (vu) {
                g.setColor(gramsci::Color::lerp(c_slot, c_bg, 0.35f));
                if (vertical) g.fillRoundedRect(vuX(i), trackTop(), kVuW, trackBottom() - trackTop(), 1.5f);
                else g.fillRoundedRect(trackLeft(), vuY(i), trackRight() - trackLeft(), kVuW, 1.5f);
            }
        }

        if (dbCurve()) {
            const float z = valueToVisual(0.0f);
            g.setColor(c_mark);
            if (vertical) {
                const float gy = trackTop() + travel() * (1.0f - z);
                g.drawLine(1.0f, gy, laneArea() - 1.0f, gy, 1.0f);
            } else {
                const float gx = trackLeft() + travel() * z;
                g.drawLine(gx, 1.0f, gx, laneArea() - 1.0f, 1.0f);
            }
        }

        drawRuler(g);
    }

    void drawKnobBackground(gramsci::Graphics& g) {
        for (int i = 0; i < nfaders; ++i) {
            float cx, cy, r, ar, aw;
            knobBox(i, cx, cy, r);
            knobArc(r, ar, aw);
            const float inner = ar - aw * 0.5f;
            const float body = inner - (show == Show::Off ? 2.0f : 5.0f);
            if (body > 3.0f) {
                g.setColor(gramsci::Color::lerp(c_bg, c_slot, 0.5f));
                g.fillEllipse(cx - body, cy - body, body * 2.0f, body * 2.0f);
            }
            g.setColor(c_slot);
            strokeArc(g, cx, cy, ar, kArcStart, kArcStart + kArcSpan, aw);
            if (vu) {
                g.setColor(gramsci::Color::lerp(c_slot, c_bg, 0.35f));
                strokeArc(g, cx, cy, r - 1.5f, kArcStart, kArcStart + kArcSpan, 3.0f);
            }
            auto tick = [&](float v, float len, float lw, const gramsci::Color& col) {
                const float a = knobAngle(valueToVisual(v));
                const float r1 = inner - 1.0f, r0 = r1 - len;
                g.setColor(col);
                g.drawLine(cx + std::cos(a) * r0, cy + std::sin(a) * r0,
                           cx + std::cos(a) * r1, cy + std::sin(a) * r1, lw);
            };
            if (show != Show::Off)
                for (const float t : rulerValues()) tick(t, 2.5f, 1.0f, c_mark);
            if (dbCurve()) tick(0.0f, 4.0f, 1.5f, c_text);
        }
    }

    void drawKnobs(gramsci::Graphics& g) {
        struct Band { float db; gramsci::Color color; };
        const Band bands[] = {{-18.0f, c_vu}, {-9.0f, c_warn}, {0.0f, c_hot}, {200.0f, c_clip}};
        // the VU follows the scale of the knob, so that 0 dB falls on the 0 dB mark
        auto level = [&](float db) {
            if (mode == Mode::Db) return valueToVisual(db);
            return std::clamp((db + 60.0f) / 72.0f, 0.0f, 1.0f);
        };
        for (int i = 0; i < nfaders; ++i) {
            float cx, cy, r, ar, aw;
            knobBox(i, cx, cy, r);
            knobArc(r, ar, aw);
            const float a = knobAngle(visual_[static_cast<size_t>(i)]);
            g.setColor(c_handle);
            strokeArc(g, cx, cy, ar, kArcStart, a, aw);
            const float inner = ar - aw * 0.5f;
            const float body = inner - (show == Show::Off ? 2.0f : 5.0f);
            const float p1 = std::max(3.0f, body - 1.0f), p0 = p1 * 0.35f;
            g.setColor(c_text);
            g.drawLine(cx + std::cos(a) * p0, cy + std::sin(a) * p0, cx + std::cos(a) * p1, cy + std::sin(a) * p1, 2.0f);
            const float db = vu_db_[static_cast<size_t>(i)];
            if (vu && db > -60.0f) {
                const float t = level(db);
                float from = 0.0f;
                for (const Band& b : bands) {
                    const float to = std::min(t, level(b.db));
                    if (to > from) {
                        g.setColor(b.color);
                        strokeArc(g, cx, cy, r - 1.5f, knobAngle(from), knobAngle(to), 3.0f);
                        from = to;
                    }
                    if (from >= t) break;
                }
            }
            if (show == Show::Val) {
                const std::string s = valueText(value_[static_cast<size_t>(i)]);
                const float fs = 7.0f, tw = textWidth(s, fs);
                const float ch = static_cast<float>(height()) / static_cast<float>(knobRows());
                g.setColor(c_text.withAlpha(0.9f));
                drawTextCY(g, s, cx - tw * 0.5f, ch * static_cast<float>(vertical ? 1 : i + 1) - kKnobRow * 0.5f - 1.0f,
                           tw + 3.0f, fs);
            }
        }
    }

    std::vector<float> rulerValues() const {
        std::vector<float> v;
        if (mode == Mode::Db) {
            for (const float db : {-60.0f, -48.0f, -36.0f, -24.0f, -12.0f, 0.0f, 6.0f, 12.0f})
                if (db >= min_val - 0.01f && db <= max_val + 0.01f) v.push_back(db);
        } else {
            for (int k = 0; k < 5; ++k) v.push_back(min_val + (max_val - min_val) * static_cast<float>(k) / 4.0f);
        }
        return v;
    }

    void drawRuler(gramsci::Graphics& g) {
        if (show == Show::Off) return;
        const std::vector<float> ticks = rulerValues();
        const float fs = 6.5f;
        if (!vertical) { drawRulerHorizontal(g, ticks, fs); return; }
        float lastY = -1e9f;
        for (const float t : ticks) {
            const std::string s = rulerText(t);
            g.setColor(c_text.withAlpha(t == 0.0f ? 0.9f : 0.65f));
            {
                const float y = valueY(t);
                if (lastY > -1e8f && std::fabs(y - lastY) < fs + 2.0f) continue;
                lastY = y;
                g.drawLine(laneArea() - 3.0f, y, laneArea() + 1.0f, y, 1.0f);
                // left aligned, with the whole width of the ruler available (no clipped minus signs)
                g.drawText(s, laneArea() + 4.0f, y - fs * 0.5f, std::max(1.0f, width() - laneArea() - 5.0f), fs);
            }
        }
    }

    // Horizontal labels are wide: 0 dB and the two ends come first, the others fill what is left
    void drawRulerHorizontal(gramsci::Graphics& g, std::vector<float> ticks, float fs) {
        if (ticks.empty()) return;
        const float lo = ticks.front(), hi = ticks.back();
        auto rank = [&](float t) { return (mode == Mode::Db && t == 0.0f) ? 0 : (t == hi || t == lo) ? 1 : 2; };
        std::stable_sort(ticks.begin(), ticks.end(), [&](float a, float b) { return rank(a) < rank(b); });
        std::vector<std::pair<float, float>> used;
        for (const float t : ticks) {
            const std::string s = rulerText(t);
            const float tw = textWidth(s, fs);
            const float x = valueX(t);
            const float left = std::clamp(x - tw * 0.5f, 1.0f, std::max(1.0f, width() - tw - 1.0f));
            bool clash = false;
            for (const auto& u : used) clash = clash || (left < u.second + 3.0f && left + tw + 3.0f > u.first);
            if (clash) continue;
            used.emplace_back(left, left + tw);
            g.setColor(c_text.withAlpha(t == 0.0f ? 0.9f : 0.65f));
            g.drawLine(x, laneArea() - 3.0f, x, laneArea() + 1.0f, 1.0f);
            g.drawText(s, left, laneArea() + 4.0f, tw + 2.0f, fs);
        }
    }

    void drawVu(gramsci::Graphics& g) const {
        if (!vu) return;
        const float span = 72.0f;   // -60..+12 dB
        struct Band { float db; gramsci::Color color; };
        const Band bands[] = {{-18.0f, c_vu}, {-9.0f, c_warn}, {0.0f, c_hot}, {12.0f, c_clip}};
        const float top = trackTop(), len = trackBottom() - trackTop();
        const float left = trackLeft(), wlen = trackRight() - trackLeft();
        for (int i = 0; i < nfaders; ++i) {
            const float t = std::clamp((vu_db_[static_cast<size_t>(i)] + 60.0f) / span, 0.0f, 1.0f);
            float from = 0.0f;
            for (const Band& b : bands) {
                const float to = std::min(t, std::clamp((b.db + 60.0f) / span, 0.0f, 1.0f));
                if (to > from) {
                    g.setColor(b.color);
                    if (vertical)
                        g.fillRect(vuX(i), top + len * (1.0f - to), kVuW, len * (to - from));
                    else
                        g.fillRect(left + wlen * from, vuY(i), wlen * (to - from), kVuW);
                }
                from = to;
                if (from >= t) break;
            }
        }
    }

    void drawValues(gramsci::Graphics& g) {
        if (show != Show::Val) return;
        const float fs = nfaders > 8 ? 6.0f : 7.0f;
        for (int i = 0; i < nfaders; ++i) {
            const std::string s = valueText(value_[static_cast<size_t>(i)]);
            const float tw = textWidth(s, fs);
            g.setColor(c_text.withAlpha(0.9f));
            if (vertical) {
                const float x = nfaders == 1
                    ? width() - kRulerW + 4.0f
                    : std::clamp(laneStart(i) + (laneSize() - tw) * 0.5f, 1.0f,
                                 std::max(1.0f, width() - tw - 1.0f));
                drawTextCY(g, s, x, static_cast<float>(height()) - 12.0f, tw + 3.0f, fs);
            } else {
                const float y = std::clamp(laneStart(i) + laneSize() * 0.5f, 1.0f, static_cast<float>(height()) - 1.0f);
                drawTextCY(g, s, static_cast<float>(width()) - kValueCol + 3.0f, y, kValueCol - 5.0f, fs);
            }
        }
    }

    void draw(gramsci::Graphics& g) {
        if (knob) { drawKnobs(g); return; }
        const float hs = handle_size;
        for (int i = 0; i < nfaders; ++i) {
            float tx, ty, tw, th;
            laneBox(i, tx, ty, tw, th);
            const float vis = visual_[static_cast<size_t>(i)];
            if (vertical) {
                const float y = trackTop() + travel() * (1.0f - vis);
                g.setColor(c_handle.withAlpha(0.55f));
                if (trackBottom() > y) g.fillRoundedRect(tx, y, tw, trackBottom() - y, tw * 0.5f);
                const float usable = std::max(8.0f, laneSize() - (vu ? kVuW + 2.0f : 2.0f));
                const float hw = std::max(1.0f, usable - 4.0f);
                gramsci::handle::draw(g, handle_style, laneStart(i) + 2.0f + hw * 0.5f, y, hs, hw, true, c_handle, 2.0f);
                if (handle_style == gramsci::handle::kRect) {
                    g.setColor(c_bg.withAlpha(0.8f));
                    const float lw = std::min(12.0f, hw * 0.5f);
                    g.fillRect(laneStart(i) + 2.0f + hw * 0.5f - lw * 0.5f, y - 0.5f, lw, 1.0f);
                }
            } else {
                const float x = trackLeft() + travel() * vis;
                g.setColor(c_handle.withAlpha(0.55f));
                if (x > trackLeft()) g.fillRoundedRect(trackLeft(), ty, x - trackLeft(), th, th * 0.5f);
                const float usable = std::max(8.0f, laneSize() - (vu ? kVuW + 2.0f : 2.0f));
                const float hh = std::max(1.0f, usable - 4.0f);
                gramsci::handle::draw(g, handle_style, x, laneStart(i) + 2.0f + hh * 0.5f, hs, hh, false, c_handle, 2.0f);
                if (handle_style == gramsci::handle::kRect) {
                    g.setColor(c_bg.withAlpha(0.8f));
                    const float lh = std::min(12.0f, hh * 0.5f);
                    g.fillRect(x - 0.5f, laneStart(i) + 2.0f + hh * 0.5f - lh * 0.5f, 1.0f, lh);
                }
            }
        }
        drawVu(g);
        drawValues(g);
    }

    // ------------------------------------------------------------------ mouse
    bool laneAt(float x, float y, int& lane) const {
        if (knob) {
            const float n = static_cast<float>(nfaders);
            const float u = vertical ? x / std::max(1.0f, static_cast<float>(width()))
                                     : y / std::max(1.0f, static_cast<float>(height()));
            lane = std::clamp(static_cast<int>(u * n), 0, nfaders - 1);
        } else if (vertical) {
            if (x >= laneArea()) return false;
            lane = std::clamp(static_cast<int>((x - 2.0f) / laneSize()), 0, nfaders - 1);
        } else {
            if (y >= laneArea()) return false;
            lane = std::clamp(static_cast<int>((y - 2.0f) / laneSize()), 0, nfaders - 1);
        }
        return true;
    }
    float mouseVisual(float x, float y) const {
        const float along = vertical ? (trackBottom() - y) : (x - trackLeft());
        return std::clamp(along / std::max(1.0f, travel()), 0.0f, 1.0f);
    }
    void mousePressed(float x, float y, int, int mods) {
        int lane = 0;
        drag_lane_ = -1;
        if (!laneAt(x, y, lane)) return;
        const double now = clock_getlogicaltime();
        const double elapsedMs = clock_gettimesince(last_click_time);
        const bool second = last_click_time > 0.0 && elapsedMs > 0.0 && elapsedMs < 250.0;
        last_click_time = now;
        if ((mods & 4) || second) {
            startLine(lane, mode == Mode::Db ? clampToRange(0.0f) : max_val, 120.0f,
                      default_easing != "linear" ? default_easing : "cubic-out", 0.0f, 0.0f);
            return;
        }
        drag_lane_ = lane;
        if (!knob) setValueFromMouse(lane, x, y);     // a knob does not jump to the click
    }
    void mouseDragged(float x, float y, float dx, float dy, int mods) {
        if (knob) {
            // relative, as gr.knob: right and up increase; Shift is fine
            if (drag_lane_ < 0) return;
            const size_t i = static_cast<size_t>(drag_lane_);
            setVisual(drag_lane_, visual_[i] + (dx - dy) * ((mods & 1) ? 0.0005f : 0.004f));
            return;
        }
        int lane = 0;
        if (!laneAt(x, y, lane)) return;
        setValueFromMouse(lane, x, y);
    }

    // ------------------------------------------------------------------ values and ramps
    void setValueFromMouse(int lane, float x, float y) { setVisual(lane, mouseVisual(x, y)); }
    void setVisual(int lane, float position) {
        const float vis = std::clamp(position, 0.0f, 1.0f);
        visual_[static_cast<size_t>(lane)] = vis;
        value_[static_cast<size_t>(lane)] = visualToValue(vis);
        setGainTarget(lane, value_[static_cast<size_t>(lane)], default_line_ms, default_easing);
        repaint(gramsci::LAYER_MAIN);
        emitControl(lane);
    }
    void setValueSilent(int lane, float v) {
        value_[static_cast<size_t>(lane)] = clampToRange(v);
        updateVisual(lane);
        gain_lin_[static_cast<size_t>(lane)] = gain_target_[static_cast<size_t>(lane)] =
            linearFromValue(value_[static_cast<size_t>(lane)]);
        ramps_[static_cast<size_t>(lane)].active = false;
        ramps_[static_cast<size_t>(lane)].animate = false;
        ramps_[static_cast<size_t>(lane)].left = ramps_[static_cast<size_t>(lane)].line_left = 0;
        repaint(gramsci::LAYER_MAIN);
    }

    void setGainTarget(int lane, float val, float ms, const std::string& easing = "linear",
                       float p1 = 0.0f, float p2 = 0.0f) {
        const size_t i = static_cast<size_t>(lane);
        const float target = linearFromValue(val);
        Ramp& r = ramps_[i];
        if (!(ms > 0.0f) || !(sr > 0.0f)) {
            gain_lin_[i] = gain_target_[i] = target;
            r.active = false;
            r.animate = false;
            r.left = r.total = 0;
            return;
        }
        gain_target_[i] = target;
        r.from = gain_lin_[i];
        r.to = target;
        r.total = std::max(1, static_cast<int>(std::round(ms * 0.001f * sr)));
        r.left = 0;
        r.curve.resize(128);
        for (int k = 0; k < 128; ++k) {
            const float t = static_cast<float>(k) / 127.0f;
            r.curve[static_cast<size_t>(k)] = gramsci::Easing::evaluate(t, easing, p1, p2);
        }
        r.curve.back() = 1.0f;
        r.active = true;
        r.animate = false;
        r.left = r.total;
    }

    void emitControl(int lane) {
        const float v = value_[static_cast<size_t>(lane)];
        if (nfaders == 1) {
            outletFloat(ctrlOut(), v);
        } else {
            t_atom a[2];
            SETFLOAT(&a[0], static_cast<float>(lane));
            SETFLOAT(&a[1], v);
            outletAnything(ctrlOut(), gensym("gain"), 2, a);
        }
    }
    void emitAll() {
        if (nfaders == 1) outletFloat(ctrlOut(), value_[0]);
        else for (int i = 0; i < nfaders; ++i) emitControl(i);
    }

    void stopLineLane(int lane) {
        Ramp& r = ramps_[static_cast<size_t>(lane)];
        r.active = false;
        r.animate = false;
        r.left = r.line_left = 0;
    }
    void startLine(int lane, float target, float timeMs, const std::string& easing, float p1, float p2) {
        stopLineLane(lane);
        target = clampToRange(target);
        setGainTarget(lane, target, timeMs, easing, p1, p2);
        if (timeMs <= 0.0f) {
            value_[static_cast<size_t>(lane)] = target;
            updateVisual(lane);
            repaint(gramsci::LAYER_MAIN);
            emitControl(lane);
            return;
        }
        Ramp& r = ramps_[static_cast<size_t>(lane)];
        r.animate = true;
        r.line_total = std::max(1, static_cast<int>(std::ceil(timeMs / line_grain_ms)));
        r.line_left = r.line_total;
        // the value follows the same easing as the audio; the clock steps it in line_grain_ms
        r.line_from = value_[static_cast<size_t>(lane)];
        r.line_to = target;
        if (!line_running) {
            line_running = true;
            clock_delay(line_clock, line_grain_ms);
        }
    }
    static void onLineTick(GrGainTilde* self) {
        gramsci::StateLock lk(self->stateMutex());
        bool any = false;
        for (int i = 0; i < self->nfaders; ++i) {
            Ramp& r = self->ramps_[static_cast<size_t>(i)];
            if (!r.animate) continue;
            any = true;
            --r.line_left;
            const float t = r.line_total > 0 ? 1.0f - static_cast<float>(r.line_left) / static_cast<float>(r.line_total) : 1.0f;
            const float x = std::clamp(t, 0.0f, 1.0f) * 127.0f;
            const int i0 = std::min(static_cast<int>(x), 126);
            const float f = x - static_cast<float>(i0);
            const float e = r.curve[static_cast<size_t>(i0)] +
                            (r.curve[static_cast<size_t>(i0 + 1)] - r.curve[static_cast<size_t>(i0)]) * f;
            self->value_[static_cast<size_t>(i)] = self->clampToRange(r.line_from + (r.line_to - r.line_from) * e);
            self->updateVisual(i);
            if (r.line_left <= 0) {
                self->value_[static_cast<size_t>(i)] = r.line_to;
                r.animate = false;
            }
            self->emitControl(i);
            self->repaint(gramsci::LAYER_MAIN);
        }
        if (any) clock_delay(self->line_clock, self->line_grain_ms);
        else self->line_running = false;
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { emitAll(); }
    void onFloat(int, float f) {
        for (int i = 0; i < nfaders; ++i) startLine(i, f, default_line_ms, default_easing, 0.0f, 0.0f);
    }
    void onList(int, int argc, t_atom* argv) {
        if (argc < 1 || argv[0].a_type != A_FLOAT) return;
        const float target = atom_getfloat(&argv[0]);
        const float ms = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(&argv[1]) : default_line_ms;
        const std::string ease = (argc >= 3) ? gramsci::AtomValue::fromAtom(argv[2]).raw : default_easing;
        const float p1 = (argc >= 4) ? atom_getfloat(&argv[3]) : 0.0f;
        const float p2 = (argc >= 5) ? atom_getfloat(&argv[4]) : 0.0f;
        for (int i = 0; i < nfaders; ++i) startLine(i, target, ms, ease, p1, p2);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "bang") { emitAll(); return; }
        if (sel == "gain" || sel == "all") {
            const bool all = sel == "all";
            const int idx = (!all && argc >= 2) ? std::clamp(static_cast<int>(num(0, 0.0f)), 0, nfaders - 1) : 0;
            const float v = (!all && argc >= 2) ? num(1, 0.0f) : num(0, 0.0f);
            const float ms = (!all && argc >= 3) ? num(2, default_line_ms) : (all && argc >= 2) ? num(1, default_line_ms) : default_line_ms;
            if (all) for (int i = 0; i < nfaders; ++i) startLine(i, v, ms, default_easing, 0.0f, 0.0f);
            else startLine(idx, v, ms, default_easing, 0.0f, 0.0f);
            return;
        }
        if (sel == "set") {
            if (argc >= 2) {
                const int idx = std::clamp(static_cast<int>(num(0, 0.0f)), 0, nfaders - 1);
                setValueSilent(idx, num(1, 0.0f));
            } else if (argc == 1) {
                for (int i = 0; i < nfaders; ++i) setValueSilent(i, num(0, 0.0f));
            }
            return;
        }
        if (sel == "faders" || sel == "mc") {
            pd_error(&hdr.pd, "[%s] %s is a creation argument", "gr.gain~", sel.c_str());
            return;
        }
        if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "easing" || sel == "curve" || sel == "reasing") {
            default_easing = gramsci::atomsToText(argc, argv);
            if (default_easing.empty() || default_easing == "line") default_easing = "linear";
            return true;
        }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "min") setRange(v, max_val);
        else if (sel == "max") setRange(min_val, v);
        else if (sel == "range") {
            if (argc < 2) return false;
            setRange(v, atom_getfloat(&argv[1]));
        } else if (sel == "mode") {
            const std::string modeName = gramsci::AtomValue::fromAtom(argv[0]).raw;
            int idx = static_cast<int>(mode);
            if (modeName == "exponential") idx = 1;
            else if (modeName == "dbfader") idx = 2;
            else if (modeName == "midi") idx = 3;
            else if (modeName == "linear" || modeName == "position" || modeName == "ctrl") idx = 0;
            else idx = gramsci::choiceIndex(argc, argv, {"lin", "log", "db", "midi"}, idx);
            const Mode next = static_cast<Mode>(idx);
            const bool untouched = (min_val == defaultMin(mode) && max_val == defaultMax(mode));
            mode = next;
            if (untouched) setRange(defaultMin(mode), defaultMax(mode));
            else setRange(min_val, max_val);
        } else if (sel == "handle") {
            handle_style = gramsci::handle::choose(argc, argv, handle_style);
            refreshGeometry();
        } else if (sel == "vert" || sel == "vertical") {
            const bool on = (v != 0.0f);
            if (on != vertical && knob) {
                const float cw = static_cast<float>(width()) / static_cast<float>(knobCols());
                const float ch = static_cast<float>(height()) / static_cast<float>(knobRows()) - valueRow();
                vertical = on;
                setSize(cw * static_cast<float>(knobCols()), (ch + valueRow()) * static_cast<float>(knobRows()));
            } else if (on != vertical) {
                // turn the faders, not just the box: keep their length and thickness, the ruler and the
                // value readout take different room in each orientation
                const float cross = (vertical ? width() : height()) - rulerSpace();
                const float along = (vertical ? height() - valueRow() : width() - valueCol());
                vertical = on;
                setSize(vertical ? cross + rulerSpace() : along + valueCol(),
                        vertical ? along + valueRow() : cross + rulerSpace());
            }
            refreshGeometry();
            for (int i = 0; i < nfaders; ++i) updateVisual(i);
        } else if (sel == "knob") {
            const bool on = (v != 0.0f);
            if (on != knob) {
                knob = on;
                const float n = static_cast<float>(nfaders), lane = vu ? 28.0f : 22.0f;
                if (knob)
                    setSize(knobCell() * static_cast<float>(knobCols()),
                            (knobCell() + valueRow()) * static_cast<float>(knobRows()));
                else if (vertical)
                    setSize(n * lane + rulerSpace() + 6.0f, 140.0f + valueRow());
                else
                    setSize(180.0f + valueCol(), n * lane + rulerSpace() + 6.0f);
                refreshGeometry();
                for (int i = 0; i < nfaders; ++i) updateVisual(i);
            }
        } else if (sel == "vu") {
            vu = (v != 0.0f);
            refreshGeometry();
            for (auto& d : vu_db_) d = -200.0f;
            for (auto& pk : peak_block) pk.store(0.0f);
        } else if (sel == "showval" || sel == "showvalue" || sel == "readout") {
            const float rowBefore = valueRow();
            if (argv[0].a_type == A_FLOAT) {
                const int idx = static_cast<int>(std::lround(atom_getfloat(&argv[0])));
                show = idx == 0 ? Show::Off : idx == 2 ? Show::Val : Show::Ruler;
            } else {
                const std::string showName = gramsci::AtomValue::fromAtom(argv[0]).raw;
                show = (showName == "off" || showName == "none") ? Show::Off
                     : (showName == "val" || showName == "value") ? Show::Val : Show::Ruler;
            }
            // the knobs keep their size: the box grows or shrinks with the value row
            if (knob && valueRow() != rowBefore && !restoringState())
                setSize(static_cast<float>(width()),
                        static_cast<float>(height()) + (valueRow() - rowBefore) * static_cast<float>(knobRows()));
        } else if (sel == "linems") default_line_ms = std::max(0.0f, v);
        else if (sel == "linegrain") line_grain_ms = std::max(1.0f, v);
        else if (sel == "guifps" || sel == "fps") { if (v > 0.0f) setGuiFps(v); }
        else if (sel == "dark") { clearThemeName(); setTheme(v != 0.0f); }
        else if (sel == "bgcolor" || sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "slotcolor" || sel == "trackcolor") c_slot = Color::fromParam(argc, argv, c_slot);
        else if (sel == "color" || sel == "handlecolor") c_handle = Color::fromParam(argc, argv, c_handle);
        else if (sel == "markcolor" || sel == "mark") c_mark = Color::fromParam(argc, argv, c_mark);
        else return false;
        return true;
    }

    void setRange(float lo, float hi) {
        min_val = lo;
        max_val = hi;
        if (min_val > max_val) std::swap(min_val, max_val);
        for (int i = 0; i < nfaders; ++i) {
            ramps_[static_cast<size_t>(i)].active = false;
            ramps_[static_cast<size_t>(i)].animate = false;
            ramps_[static_cast<size_t>(i)].left = ramps_[static_cast<size_t>(i)].line_left = 0;
            value_[static_cast<size_t>(i)] = clampToRange(value_[static_cast<size_t>(i)]);
            gain_lin_[static_cast<size_t>(i)] = gain_target_[static_cast<size_t>(i)] =
                linearFromValue(value_[static_cast<size_t>(i)]);
            updateVisual(i);
        }
        refreshGeometry();
    }

    // ------------------------------------------------------------------ saved with the patch
    void saveState(StateWriter& w) {
        if (nfaders == 1) w.msg("set", {value_[0]});
        else for (int i = 0; i < nfaders; ++i) w.msg("set", {static_cast<float>(i), value_[static_cast<size_t>(i)]});
    }
    void presetOutput() { emitAll(); }

    void declareProperties(PropertyBuilder& b) {
        b.section("Gain");
        b.addCombo("Mode", "mode", static_cast<int>(mode), {"lin", "log", "db", "midi"});
        b.addFloat("Minimum", "min", min_val);
        b.addFloat("Maximum", "max", max_val);
        b.addBool("Vertical", "vert", vertical);
        b.addBool("Knob", "knob", knob);
        b.addCombo("Handle style", "handle", handle_style, gramsci::handle::names());
        b.addBool("VU", "vu", vu);
        b.addCombo("Value display", "showval", static_cast<int>(show), {"off", "ruler", "val"});

        b.section("Ramp");
        b.addFloat("Ramp time (ms)", "linems", default_line_ms, 0.0f, 1000000.0f);
        b.addText("Easing", "easing", default_easing.c_str());
        b.addFloat("Step (ms)", "linegrain", line_grain_ms, 1.0f, 1000.0f);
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

    // ------------------------------------------------------------------ DSP
    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrGainTilde*>(w[1])->perform();
        return w + 2;
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sp[0]->s_sr > 0.0f ? sp[0]->s_sr : 48000.0f;
        block = std::max(1, sp[0]->s_n);
        gain_buf_.assign(static_cast<size_t>(nfaders), std::vector<float>(static_cast<size_t>(block), 0.0f));
        out_buf_.assign(static_cast<size_t>(nfaders), {});
        in_.assign(static_cast<size_t>(mc ? 1 : nfaders), nullptr);
        out_.assign(static_cast<size_t>(mc ? 1 : nfaders), nullptr);
        in_ch_.assign(static_cast<size_t>(mc ? 1 : nfaders), 1);
        if (mc) {
            mc_ch_ = std::clamp(sp[0]->s_nchans, 1, 128);
            in_[0] = sp[0]->s_vec;
            signal_setmultiout(&sp[1], mc_ch_);
            out_[0] = sp[1]->s_vec;
        } else {
            for (int i = 0; i < nfaders; ++i) {
                in_[static_cast<size_t>(i)] = sp[i]->s_vec;
                in_ch_[static_cast<size_t>(i)] = std::clamp(sp[i]->s_nchans, 1, 128);
                signal_setmultiout(&sp[nfaders + i], in_ch_[static_cast<size_t>(i)]);
                out_[static_cast<size_t>(i)] = sp[nfaders + i]->s_vec;
                out_buf_[static_cast<size_t>(i)].assign(
                    static_cast<size_t>(in_ch_[static_cast<size_t>(i)]) * static_cast<size_t>(block), 0.0f);
            }
        }
        for (int i = 0; i < nfaders; ++i) {
            gain_lin_[static_cast<size_t>(i)] = gain_target_[static_cast<size_t>(i)] =
                linearFromValue(value_[static_cast<size_t>(i)]);
            ramps_[static_cast<size_t>(i)].active = false;
            ramps_[static_cast<size_t>(i)].animate = false;
            ramps_[static_cast<size_t>(i)].left = ramps_[static_cast<size_t>(i)].line_left = 0;
            peak_block[static_cast<size_t>(i)].store(0.0f);
        }
        dsp_add(&GrGainTilde::performCallback, 1, this);
    }

    void perform() {
        if (block <= 0) return;
        const int n = block;
        for (int i = 0; i < nfaders; ++i) {
            Ramp& r = ramps_[static_cast<size_t>(i)];
            std::vector<float>& buf = gain_buf_[static_cast<size_t>(i)];
            float g = gain_lin_[static_cast<size_t>(i)];
            int left = r.active ? r.left : 0;
            const int total = r.total;
            float peak = 0.0f;
            const int chans = mc ? mc_ch_ : in_ch_[static_cast<size_t>(i)];
            for (int s = 0; s < n; ++s) {
                if (left > 0 && total > 0) {
                    const float t = 1.0f - static_cast<float>(left - 1) / static_cast<float>(total);
                    const float x = std::clamp(t, 0.0f, 1.0f) * 127.0f;
                    const int i0 = std::min(static_cast<int>(x), 126);
                    const float f = x - static_cast<float>(i0);
                    const float e = r.curve[static_cast<size_t>(i0)] +
                                    (r.curve[static_cast<size_t>(i0 + 1)] - r.curve[static_cast<size_t>(i0)]) * f;
                    g = r.from + (r.to - r.from) * e;
                    --left;
                    if (left <= 0) g = r.to;
                }
                buf[static_cast<size_t>(s)] = g;
            }
            gain_lin_[static_cast<size_t>(i)] = g;
            r.left = left;
            if (left <= 0) r.active = false;
            if (mc) {
                if (i < mc_ch_) {
                    const t_sample* src = in_[0] + static_cast<size_t>(i) * n;
                    t_sample* dst = out_[0] + static_cast<size_t>(i) * n;
                    for (int s = 0; s < n; ++s) {
                        const float val = static_cast<float>(src[s]) * buf[static_cast<size_t>(s)];
                        dst[s] = val;
                        const float a = std::fabs(val);
                        if (a > peak) peak = a;
                    }
                }
            } else {
                float* dstbase = out_buf_[static_cast<size_t>(i)].data();
                for (int c = 0; c < chans; ++c) {
                    const t_sample* src = in_[static_cast<size_t>(i)] + static_cast<size_t>(c) * n;
                    float* dst = dstbase + static_cast<size_t>(c) * n;
                    for (int s = 0; s < n; ++s) {
                        const float val = static_cast<float>(src[s]) * buf[static_cast<size_t>(s)];
                        dst[s] = val;
                        const float a = std::fabs(val);
                        if (a > peak) peak = a;
                    }
                }
            }
            if (peak > peak_block[static_cast<size_t>(i)].load(std::memory_order_relaxed))
                peak_block[static_cast<size_t>(i)].store(peak, std::memory_order_relaxed);
        }
        if (!mc) {
            // all inputs are read before any output is written: Pd may make an output alias another lane's input
            for (int i = 0; i < nfaders; ++i) {
                const size_t count = static_cast<size_t>(in_ch_[static_cast<size_t>(i)]) * static_cast<size_t>(n);
                std::copy(out_buf_[static_cast<size_t>(i)].begin(),
                          out_buf_[static_cast<size_t>(i)].begin() + static_cast<std::ptrdiff_t>(count),
                          out_[static_cast<size_t>(i)]);
            }
        }
        if (mc) {
            // channels beyond @faders pass unchanged
            for (int c = nfaders; c < mc_ch_; ++c) {
                const t_sample* src = in_[0] + static_cast<size_t>(c) * n;
                t_sample* dst = out_[0] + static_cast<size_t>(c) * n;
                std::copy(src, src + n, dst);
            }
        }
    }

    static void onVuTick(GrGainTilde* self) {
        gramsci::StateLock lk(self->stateMutex());
        const double now = clock_getlogicaltime();
        const float fall = 30.0f * static_cast<float>(std::max(0.0, clock_gettimesince(self->vu_time))) / 1000.0f;
        self->vu_time = now;
        bool moved = false;
        for (int i = 0; i < self->nfaders; ++i) {
            const float pk = self->peak_block[static_cast<size_t>(i)].exchange(0.0f, std::memory_order_relaxed);
            const float db = pk > 1e-9f ? 20.0f * std::log10(pk) : -200.0f;
            float level = std::max(db, self->vu_db_[static_cast<size_t>(i)] - fall);
            if (level < -60.0f) level = -200.0f;
            if (std::fabs(level - self->vu_db_[static_cast<size_t>(i)]) > 0.2f) {
                self->vu_db_[static_cast<size_t>(i)] = level;
                moved = true;
            }
        }
        if (self->vu && moved) self->repaint(gramsci::LAYER_MAIN);
        clock_delay(self->vu_clock, 50.0);
    }
};

namespace {
void registerGain() {
    static bool done = false;
    if (done) return;
    done = true;
    GrGainTilde::registerClass("gr.gain~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    GrGainTilde::registerAlias("gr.g~");
}
}  // namespace

extern "C" void setup_gr0x2egain_tilde(void) { registerGain(); }
extern "C" void setup_gr0x2egain0x7e(void) { registerGain(); }
extern "C" void setup_gr0x2eg_tilde(void) { registerGain(); }
extern "C" void setup_gr0x2eg0x7e(void) { registerGain(); }
