/**
 * @file vu.cpp
 * @brief gr.vu - level meter (dB) with channels, dB scale and channel labels in one object
 *
 * One object covers what used to be a meter + a scale + a label strip:
 *  - @channels N: N meters side by side (vertical) or stacked (horizontal)
 *  - @scale: dB scale with ticks and numbers (@scalepos near|far), @dbvals custom marks, @grid [step]
 *  - @chlabels [@chtags a b c]: channel labels (default 0..N-1)
 *  - LED (@led N, default 14) or continuous (@cont) display, peak hold per channel
 *  - @width/@height are the size of the whole object; the meters take what the scale
 *    and the labels leave. Resizable in edit mode.
 *
 * Inlets/outlets: one per channel (the value is passed through, right to left for a list), or a
 * single inlet/outlet with @listin ("idx value idx value ..." pairs, 0-based).
 * A list of N floats sets all channels. bang resets the peaks. @amp accepts linear amplitude.
 * Except @channels and @listin, every attribute has a message and a field in the properties panel.
 * Themes (gr_theme.h): @theme and [theme name(; the level zones then take the play, pause and rec colors.
 *
 * @style slim: thin bars with rounded ends and no meter well; @barwidth px, @gap px,
 * @scale ticks (marks without numbers), @unit text (e.g. dB).
 * @zones warnDb clipDb and @okcolor/@warncolor/@clipcolor apply to all styles (LED, continuous, slim).
 */

#include "gramsci.hpp"

class GrVu : public gramsci::Object<GrVu> {
public:
    static constexpr int kMaxLeds = 200;

    // --- config ---
    float db_min = -120.0f, db_max = 12.0f;
    bool vertical = false;
    int channels = 1;
    bool list_in = false;
    bool led_mode = true;
    int num_leds = 14;
    bool show_scale = false;
    bool scale_far = false;     // scale on the far side (left / top)
    bool show_grid = false;
    float grid_step = 10.0f;
    std::vector<float> db_vals; // custom scale marks
    bool show_chlabels = false;
    std::vector<std::string> ch_tags;
    bool show_peak = true;
    bool amp_in = false;
    float peak_hold_ms = 1000.0f;
    float peak_decay = 20.0f;   // dB per second
    float font_override = 0.0f;
    float data_fps = 0.0f;

    gramsci::Color c_bg, c_border, c_meter_bg, c_text, c_grid, c_zero;
    bool dark = true;
    bool custom_meter_bg = false;

    // slim style
    bool slim = false;
    bool scale_nums = true;
    float bar_w = 0.0f;                 // 0 = automatic (thin, proportional to the bar length)
    float gap_px = -1.0f;               // gap between bars, < 0 = automatic
    float warn_db = -12.0f, clip_db = -3.0f;
    gramsci::Color c_ok, c_warn, c_clip;
    std::string unit;

    // --- state ---
    std::vector<float> db, peak, pending_out;
    std::vector<double> peak_stamp;
    std::vector<char> pending_changed;
    double last_decay_ms = 0.0;
    double t0 = 0.0;
    float zero_visual = 0.85f;

    t_clock* peak_clock = nullptr;
    bool peak_clock_running = false;
    t_clock* data_clock = nullptr;
    bool data_clock_running = false, data_pending = false;

    ~GrVu() {
        if (peak_clock) clock_free(peak_clock);
        if (data_clock) clock_free(data_clock);
    }

    // A theme sets every color; its level zones replace the default zone palette
    void onTheme(const gramsci::theme::Theme& t) {
        dark            = t.dark();
        custom_meter_bg = false;
        c_bg            = t.surface;
        c_border        = t.border;
        c_meter_bg      = t.well;
        c_grid          = t.grid;
        c_zero          = t.text.withAlpha(0.40f);
        c_text          = t.text;
        c_ok            = t.vu;
        c_warn          = t.pause;
        c_clip          = t.rec;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        db_min = std::min(p.getFloat("dbmin db_min min", p.getPositionalFloat(0, -120.0f)), -1.0f);
        db_max = std::max(p.getFloat("dbmax db_max max", 12.0f), db_min + 1.0f);
        float w = p.getFloat("width w", p.getPositionalFloat(1, 200.0f));
        float h = p.getFloat("height h", p.getPositionalFloat(2, 20.0f));

        if (p.hasFlag("vert vertical v")) vertical = p.getBool("vert vertical v", true);
        else if (p.hasFlag("horiz horizontal")) vertical = !p.getBool("horiz horizontal", true);
        else vertical = h > w;

        channels = std::clamp(static_cast<int>(p.getFloat("channels chan ch", 1.0f)), 1, 64);
        list_in = p.getBool("listin", false);

        num_leds = std::clamp(static_cast<int>(p.getFloat("led leds", 14.0f)), 2, kMaxLeds);
        led_mode = !p.getBool("cont continuous", false);

        show_scale = p.getBool("scale", false);
        scale_far = p.getString("scalepos", "near") == "far";
        for (float v : p.getFloatList("dbvals scalevals")) db_vals.push_back(v);
        std::sort(db_vals.begin(), db_vals.end());
        show_grid = p.getBool("grid", false);
        if (show_grid) grid_step = std::max(1.0f, p.getFloat("grid", 10.0f));

        show_chlabels = p.getBool("chlabels chlabel", false);
        for (const auto& v : p.getValues("chtags")) ch_tags.push_back(v.raw);

        show_peak = p.getBool("peak", true);
        amp_in = p.getBool("amp", false);
        peak_hold_ms = std::max(0.0f, p.getFloat("peakhold", 1000.0f));
        peak_decay = std::max(1.0f, p.getFloat("peakdecay", 20.0f));
        font_override = std::max(0.0f, p.getFloat("fontsize fs", 0.0f));
        data_fps = std::max(0.0f, p.getFloat("datafps datashutter", 0.0f));
        float gfps = p.getFloat("guifps guishutter fps shutter", 20.0f);
        setGuiFps(gfps > 0 ? gfps : 20.0f);

        slim = p.getString("style", "classic") == "slim" || p.getBool("slim", false);
        scale_nums = p.getString("scale", "") != "ticks";
        bar_w = std::max(0.0f, p.getFloat("barwidth", 0.0f));
        gap_px = p.getFloat("gap", -1.0f);
        auto zones = p.getFloatList("zones");
        if (zones.size() >= 2) { warn_db = zones[0]; clip_db = zones[1]; }
        unit = p.getText("unit", "");

        setTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);
        c_bg     = colorArg(p, "bgcolor bg", c_bg);
        c_border = colorArg(p, "bordercolor border", c_border);
        if (p.has("meterbg meterbgcolor")) {
            c_meter_bg = colorArg(p, "meterbg meterbgcolor", c_meter_bg);
            custom_meter_bg = true;
        }
        c_text   = colorArg(p, "textcolor text", c_text);
        c_ok     = colorArg(p, "okcolor", c_ok);
        c_warn   = colorArg(p, "warncolor", c_warn);
        c_clip   = colorArg(p, "clipcolor", c_clip);

        db.assign(channels, db_min);
        peak.assign(channels, db_min);
        peak_stamp.assign(channels, 0.0);
        pending_out.assign(channels, 0.0f);
        pending_changed.assign(channels, 0);
        t0 = clock_getlogicaltime();
        computeZeroVisual();

        peak_clock = clock_new(this, reinterpret_cast<t_method>(&GrVu::onPeakTick));
        data_clock = clock_new(this, reinterpret_cast<t_method>(&GrVu::onDataTick));

        if (list_in) { createInlets(1); createOutlets(1); }
        else         { createInlets(channels); createOutlets(channels); }

        setResizable(true, 20, 20, false);
        setSize(w, h);
    }

    // ---------------------------------------------------------------- layout
    struct Geo {
        float fs = 8.0f;
        float pad = 4.0f;
        float mx = 0, my = 0, mw = 0, mh = 0;   // meter area (recessed well)
        float bx = 0, by = 0, bw = 0, bh = 0;   // inner bar area
        float scale_side = 0.0f;                // thickness of the scale strip
        float label_side = 0.0f;                // thickness of the channel-label strip
        float unit_side = 0.0f;                 // thickness of the unit strip
    };

    float fontSize() const {
        if (font_override > 0.0f) return font_override;
        return vectorText() ? 10.0f : 8.0f;
    }

    std::vector<float> scaleMarks() const {
        std::vector<float> marks;
        if (!db_vals.empty()) {
            for (float d : db_vals) if (d >= db_min && d <= db_max) marks.push_back(d);
            return marks;
        }
        static const float base[] = {-180, -120, -96, -72, -48, -36, -24, -18, -12, -6, -3, 0, 3, 6, 12, 24, 48, 90, 120, 180};
        for (float d : base) if (d >= db_min && d <= db_max) marks.push_back(d);
        if (marks.size() > 12) {
            std::vector<float> f;
            for (float d : marks) if (d == 0.0f || std::fmod(d, 12.0f) == 0.0f) f.push_back(d);
            marks = f;
        }
        // keep marks apart from the extremes
        if (!marks.empty() && marks.front() - db_min < 3.0f && marks.size() > 1) marks.erase(marks.begin());
        if (!marks.empty() && db_max - marks.back() < 3.0f && marks.size() > 1) marks.pop_back();
        return marks;
    }

    static std::string fmtDb(float d) {
        char b[24];
        std::snprintf(b, sizeof(b), "%g", static_cast<double>(d));
        return b;
    }

    std::string tag(int ch) const {
        return ch < static_cast<int>(ch_tags.size()) ? ch_tags[ch] : std::to_string(ch);
    }

    Geo geometry() const {
        Geo G;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        G.fs = fontSize();
        const float cw = charWidth(G.fs);
        G.pad = std::clamp(std::min(W, H) * 0.14f, 2.0f, 5.0f);

        if (!unit.empty()) {
            G.unit_side = vertical ? G.fs + 6.0f : static_cast<float>(unit.size()) * cw + 8.0f;
        }
        if (show_scale && !scale_nums) {
            G.scale_side = 9.0f;
        } else if (show_scale) {
            if (vertical) {
                size_t maxlen = 1;
                for (float d : scaleMarks()) maxlen = std::max(maxlen, fmtDb(d).size());
                G.scale_side = static_cast<float>(maxlen) * cw + 9.0f;
            } else {
                G.scale_side = G.fs + 8.0f;
            }
        }
        if (show_chlabels) {
            if (vertical) {
                G.label_side = G.fs + 6.0f;
            } else {
                size_t maxlen = 1;
                for (int c = 0; c < channels; ++c) maxlen = std::max(maxlen, tag(c).size());
                G.label_side = static_cast<float>(maxlen) * cw + 6.0f;
            }
        }

        const float innerW = std::max(4.0f, W - 2.0f * G.pad);
        const float innerH = std::max(4.0f, H - 2.0f * G.pad);
        if (vertical) {
            G.mx = G.pad + (scale_far ? G.scale_side : 0.0f);
            G.mw = std::max(4.0f, innerW - G.scale_side);
            G.my = G.pad;
            G.mh = std::max(4.0f, innerH - G.label_side - G.unit_side);
        } else {
            G.mx = G.pad + G.label_side;
            G.mw = std::max(4.0f, innerW - G.label_side - G.unit_side);
            G.my = G.pad + (scale_far ? G.scale_side : 0.0f);
            G.mh = std::max(4.0f, innerH - G.scale_side);
        }
        const float inset = slim ? 0.0f : 2.0f;
        G.bx = G.mx + inset; G.by = G.my + inset;
        G.bw = std::max(1.0f, G.mw - 2.0f * inset); G.bh = std::max(1.0f, G.mh - 2.0f * inset);
        return G;
    }

    // dB -> coordinate along the meter axis
    float axisPos(const Geo& G, float vis) const {
        return vertical ? G.by + G.bh - vis * G.bh : G.bx + vis * G.bw;
    }

    // rect of channel c inside the bar area
    // slim: thickness and gap of the bars (they are packed together and centred in the meter area)
    void slimMetrics(const Geo& G, float& t, float& gap) const {
        const float axisLen = vertical ? G.bh : G.bw;
        const float cross = vertical ? G.bw : G.bh;
        t = bar_w > 0.0f ? bar_w : std::clamp(axisLen * 0.018f, 3.0f, 6.0f);
        gap = gap_px >= 0.0f ? gap_px : t * 0.8f;
        const float total = channels * t + (channels - 1) * gap;
        if (total > cross && total > 0.0f) { float k = cross / total; t *= k; gap *= k; }
    }

    void channelRect(const Geo& G, int c, float& x, float& y, float& w, float& h) const {
        if (slim) {
            float t, gp;
            slimMetrics(G, t, gp);
            const float total = channels * t + (channels - 1) * gp;
            if (vertical) { x = G.bx + (G.bw - total) * 0.5f + c * (t + gp); y = G.by; w = t; h = G.bh; }
            else          { x = G.bx; y = G.by + (G.bh - total) * 0.5f + c * (t + gp); w = G.bw; h = t; }
            return;
        }
        const float gap = channels > 1 ? 3.0f : 0.0f;
        if (vertical) {
            float cwid = (G.bw - gap * (channels - 1)) / channels;
            x = G.bx + c * (cwid + gap); y = G.by; w = cwid; h = G.bh;
        } else {
            float chei = (G.bh - gap * (channels - 1)) / channels;
            x = G.bx; y = G.by + c * (chei + gap); w = G.bw; h = chei;
        }
    }

    // ---------------------------------------------------------------- drawing
    // static layer: rounded card, well, grid, scale, channel labels, border
    void drawBackground(gramsci::Graphics& g) {
        const Geo G = geometry();
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float cr = std::min(6.0f, std::min(W, H) * 0.25f);
        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, cr);
        if (!slim) {
            const float wr = std::min(3.0f, std::min(G.mw, G.mh) * 0.25f);
            g.setColor(c_meter_bg);
            if (wr > 0.5f) g.fillRoundedRect(G.mx, G.my, G.mw, G.mh, wr);
            else           g.fillRect(G.mx, G.my, G.mw, G.mh);
        }

        if (show_grid) {
            g.setColor(c_grid);
            for (float d = db_min; d <= db_max; d += grid_step) {
                if (d == db_min || d == db_max || d == 0.0f) continue;
                drawMarkLine(g, G, dbToVisual(d));
            }
        }

        if (show_scale) drawScale(g, G);
        if (show_chlabels) drawChannelLabels(g, G);
        if (!unit.empty()) {
            g.setColor(c_text);
            const float tw = textWidth(unit, G.fs);
            if (vertical) drawTextCY(g, unit, (W - tw) * 0.5f,
                                     G.my + G.mh + G.label_side + G.unit_side * 0.5f, tw + 2.0f, G.fs);
            else drawTextCY(g, unit, G.mx + G.mw + 4.0f, G.my + G.mh * 0.5f, tw + 2.0f, G.fs);
        }

        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, cr, 1.0f);
    }

    // dynamic layer: bars, peaks, 0 dB line
    void draw(gramsci::Graphics& g) {
        const Geo G = geometry();
        for (int c = 0; c < channels; ++c) drawChannel(g, G, c);

        if (!slim && 0.0f > db_min && 0.0f < db_max) {
            g.setColor(c_zero);
            drawMarkLine(g, G, dbToVisual(0.0f));
        }
    }

    void drawMarkLine(gramsci::Graphics& g, const Geo& G, float vis) const {
        float p = axisPos(G, vis);
        if (vertical) g.fillRect(G.bx, p, G.bw, 1.0f);
        else          g.fillRect(p, G.by, 1.0f, G.bh);
    }

    // filled span [v0, v1] (visual units) of channel rect
    void fillSpan(gramsci::Graphics& g, float x, float y, float w, float h, float v0, float v1, float round) const {
        float rx, ry, rw, rh;
        if (vertical) { rx = x; rw = w; ry = y + h - v1 * h; rh = (v1 - v0) * h; }
        else          { ry = y; rh = h; rx = x + v0 * w; rw = (v1 - v0) * w; }
        if (rw <= 0.0f || rh <= 0.0f) return;
        const float rr = std::min(round, std::min(rw, rh) * 0.4f);
        if (rr > 0.5f) g.fillRoundedRect(rx, ry, rw, rh, rr);
        else           g.fillRect(rx, ry, rw, rh);
    }

    void drawChannel(gramsci::Graphics& g, const Geo& G, int c) const {
        float x, y, w, h;
        channelRect(G, c, x, y, w, h);
        const float vis = dbToVisual(db[c]);
        const float axis = vertical ? h : w;

        if (slim) {
            const float t = vertical ? w : h;
            const gramsci::Color track = (custom_meter_bg || !themeName().empty())
                ? c_meter_bg : gramsci::Color::lerp(c_bg, c_text, 0.12f);
            drawZoneBar(g, x, y, w, h, vis, c, t * 0.5f, track);
            return;
        }

        if (led_mode) {
            const float step = 1.0f / static_cast<float>(num_leds);
            float gap = 2.0f;
            if (axis * step - gap < 1.0f) gap = 0.0f;
            const float gv = gap / std::max(1.0f, axis);   // gap in visual units
            const float round = gap > 0.0f ? 1.5f : 0.0f;
            const gramsci::Color unlit = gramsci::Color::lerp(c_meter_bg, c_text, dark ? 0.14f : 0.12f);
            const int peakIdx = (show_peak && peak[c] > db_min && peak[c] > db[c] + 0.05f)
                ? std::min(num_leds - 1, static_cast<int>(dbToVisual(peak[c]) / step)) : -1;
            for (int i = 0; i < num_leds; ++i) {
                const float v0 = i * step, v1 = (i + 1) * step;
                const bool lit = vis > 1e-4f && vis > v0;
                g.setColor(lit ? dbColor(visualToDb((v0 + v1) * 0.5f))
                               : (i == peakIdx ? dbColor(peak[c]) : unlit));
                fillSpan(g, x, y, w, h, v0 + gv * 0.5f, v1 - gv * 0.5f, round);
            }
        } else {
            const float t = vertical ? w : h;
            const float radius = std::min(3.0f, t * 0.35f);
            const gramsci::Color track = gramsci::Color::lerp(c_meter_bg, c_text, dark ? 0.12f : 0.10f);
            drawZoneBar(g, x, y, w, h, vis, c, radius, track);
        }
    }

    // continuous or slim bar: recessed track, rounded caps and flat zone colours
    void drawZoneBar(gramsci::Graphics& g, float x, float y, float w, float h, float vis, int c,
                     float radius, const gramsci::Color& trackColor) const {
        const float t = vertical ? w : h;
        const float r = std::min(radius, t * 0.5f);
        const float axis = vertical ? h : w;

        auto span = [&](float a, float b, bool round) {
            if (b <= a) return;
            const float rx = vertical ? x : x + a;
            const float ry = vertical ? y + h - b : y;
            const float rw = vertical ? t : b - a;
            const float rh = vertical ? b - a : t;
            const float rr = std::min(r, std::min(rw, rh) * 0.5f);
            if (round && rr > 0.5f) g.fillRoundedRect(rx, ry, rw, rh, rr);
            else                    g.fillRect(rx, ry, rw, rh);
        };

        g.setColor(trackColor);
        span(0.0f, axis, true);

        const float v = vis * axis;
        const float s1 = dbToVisual(warn_db) * axis;
        const float s2 = std::max(s1, dbToVisual(clip_db) * axis);
        if (v > 0.0f) {
            const int k = v >= s2 ? 2 : v >= s1 ? 1 : 0;
            const int first = s2 <= 0.0f ? 2 : s1 <= 0.0f ? 1 : 0;
            auto col = [&](int j) -> const gramsci::Color& { return j == 0 ? c_ok : j == 1 ? c_warn : c_clip; };
            if (first == k) {
                g.setColor(col(k));
                span(0.0f, v, true);
            } else {
                const float starts[3] = {0.0f, s1, s2};
                const float nextEdge = starts[first + 1];
                g.setColor(col(first));
                span(0.0f, std::min(nextEdge + std::min(r, (v - nextEdge) * 0.5f), v), true);
                for (int j = first + 1; j <= k; ++j) {
                    const float lo = starts[j];
                    const float hi = (j == k) ? v : starts[j + 1];
                    g.setColor(col(j));
                    if (j < k) {
                        span(lo, hi, false);
                    } else {
                        span(std::max(lo, v - 2.0f * r), v, true);
                        span(lo, v - r, false);
                    }
                }
            }
        }

        if (show_peak && peak[c] > db_min && peak[c] > db[c] + 0.05f) {
            const float pp = dbToVisual(peak[c]) * axis;
            const float half = slim ? 1.5f : 1.0f;
            g.setColor(dbColor(peak[c]));
            span(std::max(0.0f, pp - half), std::min(axis, pp + half), false);
        }
    }

    void drawScale(gramsci::Graphics& g, const Geo& G) const {
        const float fs = G.fs, cw = charWidth(fs);

        // collision filter: 0 dB first, then multiples of 12 and 6, then the rest
        std::vector<float> cand = scaleMarks();
        auto prio = [](float d) { return d == 0.0f ? 0 : std::fmod(d, 12.0f) == 0.0f ? 1 : std::fmod(d, 6.0f) == 0.0f ? 2 : 3; };
        std::stable_sort(cand.begin(), cand.end(), [&](float a, float b) {
            return prio(a) != prio(b) ? prio(a) < prio(b) : std::fabs(a) < std::fabs(b);
        });
        std::vector<std::pair<float, float>> kept; // (axis position, half extent)
        std::vector<float> marks;
        for (float d : cand) {
            float p = axisPos(G, dbToVisual(d));
            float half = vertical ? fs * 0.5f + 1.0f : static_cast<float>(fmtDb(d).size()) * cw * 0.5f + 3.0f;
            bool ok = true;
            for (const auto& k : kept) if (std::fabs(p - k.first) < half + k.second) { ok = false; break; }
            if (ok) { kept.push_back({p, half}); marks.push_back(d); }
        }

        for (float d : marks) {
            float p = axisPos(G, dbToVisual(d));
            std::string s = fmtDb(d);
            float tw = static_cast<float>(s.size()) * cw;
            g.setColor(c_text.withAlpha(0.45f));
            if (vertical) {
                float edge = scale_far ? G.mx : G.mx + G.mw;
                g.fillRect(scale_far ? edge - (scale_nums ? 3.0f : 6.0f) : edge + (scale_nums ? 0.0f : 3.0f), p, 3.0f, 1.0f);
                if (!scale_nums) continue;
                g.setColor(c_text);
                float tx = scale_far ? edge - 5.0f - tw : edge + 5.0f;
                float cy = std::clamp(p, G.pad + fs * 0.5f, G.my + G.mh - fs * 0.5f);
                drawTextCY(g, s, tx, cy, tw + 2.0f, fs);
            } else {
                float edge = scale_far ? G.my : G.my + G.mh;
                g.fillRect(p, scale_far ? edge - (scale_nums ? 3.0f : 6.0f) : edge + (scale_nums ? 0.0f : 3.0f), 1.0f, 3.0f);
                if (!scale_nums) continue;
                g.setColor(c_text);
                float tx = std::clamp(p - tw * 0.5f, G.mx, G.mx + G.mw - tw);
                float cy = scale_far ? edge - 5.0f - fs * 0.5f : edge + 5.0f + fs * 0.5f;
                drawTextCY(g, s, tx, cy, tw + 2.0f, fs);
            }
        }
    }

    void drawChannelLabels(gramsci::Graphics& g, const Geo& G) const {
        const float fs = G.fs, cw = charWidth(fs);
        g.setColor(c_text);
        for (int c = 0; c < channels; ++c) {
            float x, y, w, h; channelRect(G, c, x, y, w, h);
            std::string s = tag(c);
            float tw = static_cast<float>(s.size()) * cw;
            if (vertical) drawTextCY(g, s, x + (w - tw) * 0.5f, G.my + G.mh + G.label_side * 0.5f, tw + 2.0f, fs);
            else          drawTextCY(g, s, G.mx - 4.0f - tw, y + h * 0.5f, tw + 2.0f, fs);
        }
    }

    // --------------------------------------------------------------- messages
    void onBang(int) { resetPeaks(); }

    void onFloat(int, float f) {
        setChannelValue(0, f);
        output(0, f);
    }

    void onList(int, int argc, t_atom* argv) {
        if (list_in) {
            // pairs: index value ...
            for (int i = 0; i + 1 < argc; i += 2) {
                if (argv[i].a_type != A_FLOAT || argv[i + 1].a_type != A_FLOAT) continue;
                int ch = static_cast<int>(atom_getfloat(&argv[i]));
                if (ch >= 0 && ch < channels) setChannelValue(ch, atom_getfloat(&argv[i + 1]));
            }
            outletList(0, argc, argv);
        } else {
            const int n = std::min(argc, channels);
            for (int i = 0; i < n; ++i)
                if (argv[i].a_type == A_FLOAT) setChannelValue(i, atom_getfloat(&argv[i]));
            // outlets fire from right to left
            for (int i = n - 1; i >= 0; --i)
                if (argv[i].a_type == A_FLOAT) queueOutput(i, atom_getfloat(&argv[i]));
            flushIfIdle();
        }
    }

    void onInlet(int idx, t_symbol* s, int argc, t_atom* argv) {
        if (list_in || idx < 0 || idx >= channels) return;
        if (s == &s_bang) resetPeaks();
        else if ((s == &s_float || s == &s_list) && argc >= 1 && argv[0].a_type == A_FLOAT) {
            const float f = atom_getfloat(&argv[0]);
            setChannelValue(idx, f);
            output(idx, f);
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "reset") resetPeaks();
        else if (sel == "values") onList(0, argc, argv);
        else if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        // fields that may be left empty
        if (sel == "chtags") { ch_tags = words(argc, argv); return true; }
        if (sel == "dbvals" || sel == "scalevals") {
            db_vals.clear();
            for (const auto& word : words(argc, argv)) {
                char* end = nullptr;
                const float d = std::strtof(word.c_str(), &end);
                if (end != word.c_str() && *end == '\0') db_vals.push_back(d);
            }
            std::sort(db_vals.begin(), db_vals.end());
            return true;
        }
        if (sel == "unit") { unit = gramsci::atomsToText(argc, argv); return true; }
        t_atom one;
        if (argc < 1) {           // a switch sent without a value turns it on
            if (sel != "cont" && sel != "peak" && sel != "scale" && sel != "grid" && sel != "chlabels" &&
                sel != "dark" && sel != "light") return false;
            SETFLOAT(&one, 1.0f);
            argv = &one;
            argc = 1;
        }
        const float v = argv[0].a_type == A_FLOAT ? atom_getfloat(&argv[0]) : 0.0f;
        const bool on = argv[0].a_type != A_FLOAT || v != 0.0f;

        if (sel == "dbmin") setRange(std::min(v, std::min(-1.0f, db_max - 1.0f)), db_max);
        else if (sel == "dbmax") setRange(db_min, std::max(v, db_min + 1.0f));
        else if (sel == "vert" || sel == "vertical") {
            // turn the box too, unless it was already drawn for that orientation
            const int w = width(), h = height();
            const bool turn = on != vertical && (on ? w > h : h > w);
            vertical = on;
            if (turn) setSize(static_cast<float>(h), static_cast<float>(w));
        } else if (sel == "leds" || sel == "led") {
            led_mode = true;
            num_leds = std::clamp(static_cast<int>(v), 2, kMaxLeds);
            computeZeroVisual();
        } else if (sel == "ledcount") {
            num_leds = std::clamp(static_cast<int>(v), 2, kMaxLeds);
            computeZeroVisual();
        } else if (sel == "cont") { led_mode = !on; computeZeroVisual(); }
        else if (sel == "amp") amp_in = on;
        else if (sel == "peak") { show_peak = on; resetPeaks(); }
        else if (sel == "peakhold") peak_hold_ms = std::max(0.0f, v);
        else if (sel == "peakdecay") peak_decay = std::max(1.0f, v);
        else if (sel == "scale") {
            const int i = gramsci::choiceIndex(argc, argv, {"off", "numbers", "ticks"}, argv[0].a_type == A_FLOAT && on ? 1 : -1);
            if (i < 0) return false;
            show_scale = i > 0;
            if (show_scale) scale_nums = (i == 1);
        } else if (sel == "scalepos") {
            scale_far = gramsci::choiceIndex(argc, argv, {"near", "far"}, scale_far ? 1 : 0) == 1;
        } else if (sel == "grid") {
            show_grid = on;
            if (v > 1.0f) grid_step = v;
        } else if (sel == "gridstep") grid_step = std::max(1.0f, v);
        else if (sel == "chlabels") show_chlabels = on;
        else if (sel == "fontsize") font_override = std::clamp(v, 0.0f, 96.0f);
        else if (sel == "style") {
            slim = gramsci::choiceIndex(argc, argv, {"classic", "slim"}, slim ? 1 : 0) == 1;
        } else if (sel == "barwidth") bar_w = std::max(0.0f, v);
        else if (sel == "gap") gap_px = v;
        else if (sel == "zones") {
            if (argc < 2) return false;
            warn_db = v;
            clip_db = atom_getfloat(&argv[1]);
        } else if (sel == "warndb") warn_db = v;
        else if (sel == "clipdb") clip_db = v;
        else if (sel == "guifps" || sel == "fps") { if (v > 0.0f) setGuiFps(v); }
        else if (sel == "datafps") {
            data_fps = std::max(0.0f, v);
            if (data_fps == 0.0f && data_clock_running) {
                clock_delay(data_clock, 0.0);   // send what is waiting, from Pd's scheduler
                data_pending = true;
            }
        } else if (sel == "dark") { setTheme(on); clearThemeName(); }
        else if (sel == "light") { setTheme(!on); clearThemeName(); }
        else if (sel == "bgcolor" || sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "bordercolor" || sel == "border") c_border = Color::fromParam(argc, argv, c_border);
        else if (sel == "meterbg" || sel == "meterbgcolor") {
            c_meter_bg = Color::fromParam(argc, argv, c_meter_bg);
            custom_meter_bg = true;
        } else if (sel == "textcolor" || sel == "text") c_text = Color::fromParam(argc, argv, c_text);
        else if (sel == "okcolor") c_ok = Color::fromParam(argc, argv, c_ok);
        else if (sel == "warncolor") c_warn = Color::fromParam(argc, argv, c_warn);
        else if (sel == "clipcolor") c_clip = Color::fromParam(argc, argv, c_clip);
        else return false;
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        std::string tags, marks;
        for (const auto& t : ch_tags) tags += (tags.empty() ? "" : " ") + t;
        for (float d : db_vals) marks += (marks.empty() ? "" : " ") + fmtDb(d);

        b.section("General");
        b.addCombo("Style", "style", slim ? 1 : 0, {"classic", "slim"});
        b.addBool("Vertical", "vert", vertical);
        b.addFloat("Minimum (dB)", "dbmin", db_min, -1000.0f, -1.0f);
        b.addFloat("Maximum (dB)", "dbmax", db_max, -999.0f, 1000.0f);
        b.addBool("Linear amplitude input", "amp", amp_in);
        b.addFloat("Output limit (per s)", "datafps", data_fps, 0.0f, 1000.0f);
        b.addFloat("Redraw rate (fps)", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Meter");
        b.addBool("Continuous (classic)", "cont", !led_mode);
        b.addInt("LEDs (classic)", "ledcount", num_leds, 2, kMaxLeds);
        b.addFloat("Bar width (slim, 0 auto)", "barwidth", bar_w, 0.0f, 1000.0f);
        b.addFloat("Bar gap (slim, -1 auto)", "gap", gap_px, -1.0f, 1000.0f);
        b.addFloat("Warning from (dB)", "warndb", warn_db);
        b.addFloat("Clip from (dB)", "clipdb", clip_db);
        b.addBool("Peak hold", "peak", show_peak);
        b.addFloat("Hold time (ms)", "peakhold", peak_hold_ms, 0.0f, 1000000.0f);
        b.addFloat("Decay (dB/s)", "peakdecay", peak_decay, 1.0f, 10000.0f);

        b.section("Scale and labels");
        b.addCombo("Scale", "scale", !show_scale ? 0 : scale_nums ? 1 : 2, {"off", "numbers", "ticks"});
        b.addCombo("Scale side", "scalepos", scale_far ? 1 : 0, {"near", "far"});
        b.addText("Marks (dB)", "dbvals", marks.c_str());
        b.addBool("Grid", "grid", show_grid);
        b.addFloat("Grid step (dB)", "gridstep", grid_step, 1.0f, 1000.0f);
        b.addBool("Channel labels", "chlabels", show_chlabels);
        b.addText("Channel names", "chtags", tags.c_str());
        b.addText("Unit", "unit", unit.c_str());
        b.addFloat("Font size (0 auto)", "fontsize", font_override, 0.0f, 96.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Border", "bordercolor", c_border.toHex().c_str());
        b.addColor("Meter area / track", "meterbg", c_meter_bg.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
        b.addColor("Normal zone", "okcolor", c_ok.toHex().c_str());
        b.addColor("Warning zone", "warncolor", c_warn.toHex().c_str());
        b.addColor("Clip zone", "clipcolor", c_clip.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

private:
    // Words of a text field: separate atoms (messages, Tk dialog) or one symbol with spaces (native panel)
    static std::vector<std::string> words(int argc, const t_atom* argv) {
        std::istringstream in(gramsci::atomsToText(argc, argv));
        std::vector<std::string> out;
        std::string w;
        while (in >> w) out.push_back(w);
        return out;
    }

    // Unified slate palette matching the other gramsci objects; dark and light
    void setTheme(bool isDark) {
        using gramsci::Color;
        dark            = isDark;
        custom_meter_bg = false;
        if (dark) {
            c_bg       = Color(30, 34, 44, 255);
            c_border   = Color(55, 62, 78, 255);
            c_meter_bg = Color(22, 25, 33, 255);
            c_grid     = Color(48, 55, 70, 180);
            c_zero     = Color(150, 160, 180, 96);
            c_text     = Color(150, 160, 180, 255);
            c_ok       = Color(95, 168, 140, 255);
            c_warn     = Color(201, 160, 107, 255);
            c_clip     = Color(214, 104, 128, 255);
        } else {
            c_bg       = Color(240, 242, 246, 255);
            c_border   = Color(195, 200, 210, 255);
            c_meter_bg = Color(224, 228, 236, 255);
            c_grid     = Color(195, 202, 215, 180);
            c_zero     = Color(80, 90, 110, 96);
            c_text     = Color(80, 90, 110, 255);
            c_ok       = Color(58, 148, 112, 255);
            c_warn     = Color(194, 138, 56, 255);
            c_clip     = Color(200, 68, 92, 255);
        }
    }

    // channels sitting at the old floor follow the new one
    void setRange(float lo, float hi) {
        for (int c = 0; c < channels; ++c) {
            if (db[c] <= db_min) db[c] = lo;
            if (peak[c] <= db_min) peak[c] = lo;
        }
        db_min = lo;
        db_max = hi;
        computeZeroVisual();
    }

    // ------------------------------------------------------------- transfer
    void computeZeroVisual() {
        if (db_max <= 0.0f) {
            zero_visual = 1.0f;   // the scale ends at (or below) 0 dB
        } else if (led_mode) {
            float step = 1.0f / static_cast<float>(num_leds);
            zero_visual = std::floor(0.85f / step + 0.5f) * step;
        } else {
            zero_visual = 0.85f;
        }
    }

    // part of the meter taken by the levels up to d <= 0 dB
    float curveBelowZero(float d) const {
        const float z = zero_visual;
        float lin = std::clamp((d - db_min) / (0.0f - db_min), 0.0f, 1.0f);
        if (lin < 0.5f) return (0.2f * z) * (lin / 0.5f);
        if (lin < 0.833f) return 0.2f * z + 0.3f * z * ((lin - 0.5f) / (0.833f - 0.5f));
        return 0.5f * z + 0.5f * z * ((lin - 0.833f) / (1.0f - 0.833f));
    }

    // visual position of the top of the range, below 1 only when the maximum is under 0 dB
    float curveTop() const { return db_max < 0.0f ? std::max(1e-6f, curveBelowZero(db_max)) : 1.0f; }

    float dbToVisual(float d) const {
        d = std::clamp(d, db_min, db_max);
        const float z = zero_visual;
        if (d <= 0.0f) return curveBelowZero(d) / curveTop();
        return z + (1.0f - z) * (d / std::max(1e-6f, db_max));
    }

    float visualToDb(float v) const {
        v = std::clamp(v, 0.0f, 1.0f) * curveTop();
        const float z = zero_visual;
        if (v <= z) {
            float lin;
            if (v < 0.2f * z) lin = 0.5f * (v / (0.2f * z));
            else if (v < 0.5f * z) lin = 0.5f + 0.333f * ((v - 0.2f * z) / (0.3f * z));
            else lin = 0.833f + 0.167f * ((v - 0.5f * z) / (0.5f * z));
            return db_min + lin * (0.0f - db_min);
        }
        return ((v - z) / (1.0f - z)) * db_max;
    }

    // flat zone colour split at @zones (shared across LED, continuous and slim)
    gramsci::Color dbColor(float d) const {
        return d >= clip_db ? c_clip : d >= warn_db ? c_warn : c_ok;
    }

    // ----------------------------------------------------------- input / peaks
    double nowMs() const { return clock_gettimesince(t0); }

    void updatePeaks() {
        const double now = nowMs();
        const double dt = std::max(0.0, now - last_decay_ms);
        last_decay_ms = now;
        for (int c = 0; c < channels; ++c) {
            if (db[c] >= peak[c]) {
                peak[c] = db[c];
                peak_stamp[c] = now;
            } else if (now - peak_stamp[c] > peak_hold_ms) {
                peak[c] = std::max(db[c], peak[c] - peak_decay * static_cast<float>(dt) / 1000.0f);
            }
        }
    }

    bool peaksSettled() const {
        for (int c = 0; c < channels; ++c) if (peak[c] > db[c] + 0.01f && peak[c] > db_min) return false;
        return true;
    }

    void armPeakClock() {
        if (show_peak && !peak_clock_running && !peaksSettled()) {
            peak_clock_running = true;
            clock_delay(peak_clock, 50.0);
        }
    }

    static void onPeakTick(GrVu* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->peak_clock_running = false;
        self->updatePeaks();
        self->repaint(gramsci::LAYER_MAIN);
        self->armPeakClock();
    }

    void resetPeaks() {
        for (int c = 0; c < channels; ++c) { peak[c] = db[c]; peak_stamp[c] = nowMs(); }
        repaint(gramsci::LAYER_MAIN);
    }

    void setChannelValue(int ch, float f) {
        float v = f;
        if (amp_in) v = 20.0f * std::log10(std::max(1e-9f, std::fabs(f)));
        if (std::isnan(v)) v = db_min;
        updatePeaks();            // the level held until now counts for the peak hold
        db[ch] = v;
        updatePeaks();
        armPeakClock();
        repaint(gramsci::LAYER_MAIN);
    }

    // ----------------------------------------------------------------- output
    // With @datafps, values wait for the next slot (only the newest of each channel is kept)
    void queueOutput(int ch, float f) {
        if (data_fps > 0.0f) {
            pending_out[ch] = f;
            pending_changed[ch] = 1;
            if (data_clock_running) data_pending = true;
        } else {
            pending_changed[ch] = 0;      // a newer value replaces one still waiting
            outletFloat(ch, f);
        }
    }

    void flushIfIdle() {
        if (data_fps <= 0.0f || data_clock_running) return;
        data_clock_running = true;
        clock_delay(data_clock, 1000.0 / static_cast<double>(data_fps));
        flushOutputs();
    }

    void output(int ch, float f) {
        queueOutput(ch, f);
        flushIfIdle();
    }

    void flushOutputs() {
        for (int c = channels - 1; c >= 0; --c) {
            if (pending_changed[c]) { pending_changed[c] = 0; outletFloat(c, pending_out[c]); }
        }
    }

    static void onDataTick(GrVu* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->data_clock_running = false;
        if (self->data_pending) {
            self->data_pending = false;
            if (self->data_fps > 0.0f) self->flushIfIdle();
            else self->flushOutputs();
        }
    }
};

extern "C" void setup_gr0x2evu(void) {
    GrVu::registerClass("gr.vu");
}
