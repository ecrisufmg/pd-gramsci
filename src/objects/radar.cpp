/**
 * @file radar.cpp
 * @brief gr.radar - 2D polar radar for directional detections, events and lobes (C++17, gramsci.hpp)
 *
 * Input list: <group> <angle_deg> <strength> [<level> [<freq> [<spread_deg>]]]
 *   group      index from 0 (selects hue in 'group' color mode)
 *   angle_deg  degrees; default counter-clockwise (0 = top, +90 = left, -90 = right; @cw 1 flips to clockwise)
 *   strength   0..1 radial distance from center (also narrows lobe width via @focus)
 *   level      0..2 linear (or negative dB in -100..0); controls dot size, 'level' color and lobe reach (@levelweight)
 *   freq       optional Hz metadata
 *   spread_deg optional per-detection lobe half-angle in degrees (overrides @spread)
 *
 * Modes (@mode):
 *   0 / dots  - decaying or persistent dots (with optional soft halo)
 *   1 / lobe  - angular peak-hold lobe
 *   2 / both  - lobe + dots (default)
 *
 * Lobe modes (@lobemode):
 *   0 / adaptive  - smooth curved petals; @focus narrows strong coherent detections and widens weak/diffuse
 *                   ones, and @levelweight scales reach by level when provided (default)
 *   1 / uniform   - smooth curved petals with fixed half-angle @spread and pure strength reach
 *   2 / histogram - discrete angular sector wedges (@bins slices, rose diagram) without neighbor spreading
 *
 * Interactive click/drag (@mouse 1, default): spawns a detection and outputs <angle_deg> <strength>.
 * Idle clock stops automatically once all decaying elements have faded out (0% idle CPU).
 */

#include "gramsci.hpp"
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

class GrRadar : public gramsci::Object<GrRadar> {
public:
    struct Detection {
        int group = 0;
        float angle_deg = 0.0f;
        float strength = 0.0f;
        float level = 0.75f;
        float freq = 0.0f;
        float spread_deg = -1.0f;
        bool has_level = false;
        int age = 0;
    };

    static constexpr size_t kMaxDetections = 1024;
    static constexpr int kMaxGroups = 1024;
    static constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    static constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;

    std::vector<Detection> detections;
    std::vector<float> bins;

    int mode = 2;              // 0 = dots, 1 = lobe, 2 = both
    int lobe_mode = 0;         // 0 = adaptive, 1 = uniform, 2 = histogram
    int color_by = 0;          // 0 = group, 1 = level, 2 = accent
    int num_groups = 8;
    bool distinct_mode = true;
    bool cw_mode = false;      // false = CCW (Ambisonics: +90 left), true = CW (+90 right)
    bool halo_mode = true;
    bool mouse_mode = true;
    bool show_labels = true;
    bool dark_mode = true;

    float gain = 1.0f;
    int max_age = 24;          // frames; 0 = persistent until clear
    int num_bins = 72;
    float spread_deg = 36.0f;  // base lobe half-width in degrees
    float focus_amt = 0.5f;    // 0..0.9: high strength narrows lobe, low strength widens it
    float level_weight = 1.0f; // 0..1: weights lobe reach by normalized level when provided
    float decay_rate = 0.92f;  // per frame; 1 = hold until clear
    float tick_ms = 1000.0f / 30.0f;

    gramsci::Color c_bg;
    gramsci::Color c_grid;
    gramsci::Color c_lobe;
    gramsci::Color c_text;

    t_clock* tick_clock = nullptr;
    bool tick_running = false;
    int click_group_counter = 0;

    ~GrRadar() {
        if (tick_clock) clock_free(tick_clock);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark_mode = t.dark();
        c_bg   = t.surface;
        c_grid = t.grid;
        c_lobe = t.graph;
        c_text = gramsci::Color::lerp(t.textDim, t.text, 0.5f);
    }

    static int parseModeSym(const std::string& s, int fallback) {
        if (s == "dots" || s == "points") return 0;
        if (s == "lobe") return 1;
        if (s == "both") return 2;
        return fallback;
    }

    static int parseLobeModeSym(const std::string& s, int fallback) {
        if (s == "adaptive" || s == "focus" || s == "dynamic") return 0;
        if (s == "uniform" || s == "fixed") return 1;
        if (s == "histogram" || s == "hist" || s == "bins" || s == "rose") return 2;
        return fallback;
    }

    static int parseColorBySym(const std::string& s, int fallback) {
        if (s == "group" || s == "band" || s == "bands") return 0;
        if (s == "level") return 1;
        if (s == "accent" || s == "single") return 2;
        return fallback;
    }

    void setup(const gramsci::ArgParser& p) {
        float w = p.getFloat("w width", 180.0f);
        float h = p.getFloat("h height", 180.0f);
        if (p.hasFlag("size")) {
            w = h = p.getFloat("size", 180.0f);
        }
        setResizable(true, 48, 48, false);
        setSize(w, h);

        if (p.has("mode")) {
            std::string ms = p.getString("mode");
            mode = ms.empty()
                ? std::clamp(static_cast<int>(p.getFloat("mode", 2.0f)), 0, 2)
                : parseModeSym(ms, 2);
        }
        if (p.has("lobemode")) {
            std::string ls = p.getString("lobemode");
            lobe_mode = ls.empty()
                ? std::clamp(static_cast<int>(p.getFloat("lobemode", 0.0f)), 0, 2)
                : parseLobeModeSym(ls, 0);
        }
        if (p.has("colorby color")) {
            std::string cs = p.getString("colorby color");
            color_by = cs.empty()
                ? std::clamp(static_cast<int>(p.getFloat("colorby color", 0.0f)), 0, 2)
                : parseColorBySym(cs, 0);
        }

        num_groups = std::clamp(static_cast<int>(p.getFloat("num groups bands", 8.0f)), 1, kMaxGroups);
        distinct_mode = p.getBool("distinct", true);
        cw_mode = p.getBool("cw", false);
        halo_mode = p.getBool("halo", true);
        mouse_mode = p.getBool("mouse", true);
        show_labels = p.getBool("labels", true);

        gain = std::max(0.0f, p.getFloat("gain", 1.0f));
        max_age = std::clamp(static_cast<int>(p.getFloat("maxage", 24.0f)), 0, 10000);
        num_bins = std::clamp(static_cast<int>(p.getFloat("bins", 72.0f)), 4, 360);
        spread_deg = std::clamp(p.getFloat("spread", 36.0f), 2.0f, 180.0f);
        focus_amt = std::clamp(p.getFloat("focus", 0.5f), 0.0f, 0.9f);
        level_weight = std::clamp(p.getFloat("levelweight", 1.0f), 0.0f, 1.0f);
        decay_rate = std::clamp(p.getFloat("decay", 0.92f), 0.0f, 1.0f);

        float fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);
        tick_ms = 1000.0f / fps;

        dark_mode = p.getBool("dark", true) && !p.hasFlag("light");
        applyTheme(dark_mode);
        useTheme(p);
        c_bg   = colorArg(p, "bgcolor bg", c_bg);
        c_grid = colorArg(p, "gridcolor grid", c_grid);
        c_lobe = colorArg(p, "lobecolor lobe", c_lobe);
        c_text = colorArg(p, "textcolor text", c_text);

        bins.assign(static_cast<size_t>(num_bins), 0.0f);
        tick_clock = clock_new(this, reinterpret_cast<t_method>(&GrRadar::onTick));

        createInlets(1);
        createOutlets(1);
    }

    void applyTheme(bool isDark) {
        using gramsci::Color;
        dark_mode = isDark;
        c_bg   = Color::fromHSB(0.0f, 0.0f, dark_mode ? 0.16f : 0.92f);
        c_grid = Color::fromHSB(0.0f, 0.0f, dark_mode ? 0.48f : 0.58f);
        c_lobe = Color(100, 149, 237, 255);
        c_text = Color::fromHSB(0.0f, 0.0f, dark_mode ? 0.82f : 0.25f);
    }

    struct Geo {
        float w, h, cx, cy, r;
    };

    Geo geometry() const {
        const float w = static_cast<float>(width());
        const float h = static_cast<float>(height());
        const float r = std::max(4.0f, std::min(w, h) * 0.5f - 10.0f);
        return {w, h, w * 0.5f, h * 0.5f, r};
    }

    void polarPoint(const Geo& G, float angleDeg, float normRadius, float& x, float& y) const {
        const float rad = angleDeg * kDegToRad;
        const float s = cw_mode ? std::sin(rad) : -std::sin(rad);
        x = G.cx + normRadius * G.r * s;
        y = G.cy - normRadius * G.r * std::cos(rad);
    }

    // Layer 0: cached polar grid, rings and optional angle labels
    void drawBackground(gramsci::Graphics& g) {
        const Geo G = geometry();

        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, G.w, G.h, 6.0f);

        for (int step = 0; step < 16; ++step) {
            const float deg = step * 22.5f;
            float x2 = 0.0f, y2 = 0.0f;
            polarPoint(G, deg, 1.0f, x2, y2);
            const float intensity = (step % 4 == 0) ? 0.90f : ((step % 2 == 0) ? 0.55f : 0.28f);
            g.setColor(c_grid.withAlpha(intensity));
            g.drawLine(G.cx, G.cy, x2, y2, 1.0f);
        }

        g.setColor(c_grid.withAlpha(0.95f));
        g.strokeEllipse(G.cx - G.r, G.cy - G.r, G.r * 2.0f, G.r * 2.0f, 1.2f);
        g.setColor(c_grid.withAlpha(0.60f));
        g.strokeEllipse(G.cx - G.r * 0.5f, G.cy - G.r * 0.5f, G.r, G.r, 1.0f);

        if (!show_labels || G.r < 34.0f) return;
        const float fs = std::max(8.0f, std::round(G.r / 11.0f));
        const float k = fs / 8.0f;
        auto label = [&](const char* text, float mx, float my) {
            const float tw = textWidth(text, fs);
            g.setColor(c_bg);
            g.fillRect(mx - tw * 0.5f - 2.0f, my - fs * 0.55f, tw + 4.0f, fs * 1.1f);
            g.setColor(c_text);
            drawTextCY(g, text, mx - tw * 0.5f, my, tw + 2.0f, fs);
        };
        const float inset = 4.0f * k + fs * 0.5f;
        const char* leftLbl  = cw_mode ? "-90" : "90";
        const char* rightLbl = cw_mode ? "90"  : "-90";
        label("0",      G.cx, G.cy - G.r + inset);
        label("180",    G.cx, G.cy + G.r - inset);
        label(leftLbl,  G.cx - G.r + 4.0f * k + textWidth(leftLbl, fs) * 0.5f, G.cy);
        label(rightLbl, G.cx + G.r - 4.0f * k - textWidth(rightLbl, fs) * 0.5f, G.cy);
    }

    // Layer 1: dynamic lobe and/or detections
    void draw(gramsci::Graphics& g) {
        const Geo G = geometry();

        if ((mode == 1 || mode == 2) && !bins.empty()) {
            bool hasLobe = false;
            for (float b : bins) {
                if (b > 0.001f) { hasLobe = true; break; }
            }
            if (hasLobe) {
                const int nb = static_cast<int>(bins.size());
                gramsci::Path path;
                bool started = false;

                if (lobe_mode == 2) {
                    // Histogram / rose diagram: discrete angular sector wedges per bin
                    const float step = 360.0f / static_cast<float>(nb);
                    const int arcSteps = std::max(2, static_cast<int>(std::ceil(step / 3.0f)));
                    for (int i = 0; i < nb; ++i) {
                        const float nr = std::clamp(bins[static_cast<size_t>(i)] * gain, 0.0f, 1.0f);
                        const float degStart = (static_cast<float>(i) - 0.5f) * step;
                        for (int a = 0; a <= arcSteps; ++a) {
                            const float deg = degStart + step * static_cast<float>(a) / static_cast<float>(arcSteps);
                            float x = 0.0f, y = 0.0f;
                            polarPoint(G, deg, nr, x, y);
                            if (!started) {
                                path.moveTo(x, y);
                                started = true;
                            } else {
                                path.lineTo(x, y);
                            }
                        }
                    }
                } else {
                    // Fillet sharp V-valleys between overlapping lobes while keeping peak heights intact
                    std::vector<float> smooth(static_cast<size_t>(nb));
                    for (int i = 0; i < nb; ++i) {
                        const float prev = bins[static_cast<size_t>((i - 1 + nb) % nb)];
                        const float curr = bins[static_cast<size_t>(i)];
                        const float next = bins[static_cast<size_t>((i + 1) % nb)];
                        const float avg  = 0.5f * (prev + next);
                        smooth[static_cast<size_t>(i)] = (curr < avg && prev > 0.001f && next > 0.001f)
                            ? (curr + 0.45f * (avg - curr))
                            : curr;
                    }

                    // Evaluate periodic Catmull-Rom spline at ~1.5 deg resolution for smooth curved petals
                    const int subdiv = std::max(1, (240 + nb - 1) / nb);
                    const int totalPts = nb * subdiv;
                    for (int s = 0; s < totalPts; ++s) {
                        const int i1 = s / subdiv;
                        const float t = static_cast<float>(s % subdiv) / static_cast<float>(subdiv);
                        const float p0 = smooth[static_cast<size_t>((i1 - 1 + nb) % nb)];
                        const float p1 = smooth[static_cast<size_t>(i1)];
                        const float p2 = smooth[static_cast<size_t>((i1 + 1) % nb)];
                        const float p3 = smooth[static_cast<size_t>((i1 + 2) % nb)];
                        const float t2 = t * t;
                        const float t3 = t2 * t;
                        const float val = 0.5f * ((2.0f * p1)
                            + (-p0 + p2) * t
                            + (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2
                            + (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3);
                        const float nr = std::clamp(val * gain, 0.0f, 1.0f);
                        const float deg = 360.0f * static_cast<float>(s) / static_cast<float>(totalPts);
                        float x = 0.0f, y = 0.0f;
                        polarPoint(G, deg, nr, x, y);
                        if (!started) {
                            path.moveTo(x, y);
                            started = true;
                        } else {
                            path.lineTo(x, y);
                        }
                    }
                }
                path.close();
                g.setColor(c_lobe.withAlpha(0.24f));
                g.fillPath(path);
                g.setColor(c_lobe);
                g.strokePath(path, 1.8f);
            }
        }

        if (mode == 0 || mode == 2) {
            for (const auto& d : detections) {
                const float ageFactor = (max_age > 0)
                    ? (1.0f - static_cast<float>(d.age) / static_cast<float>(max_age))
                    : 1.0f;
                if (ageFactor <= 0.0f) continue;

                const float nr = std::clamp(d.strength * gain, 0.0f, 1.0f);
                float x = 0.0f, y = 0.0f;
                polarPoint(G, d.angle_deg, nr, x, y);

                float normLevel = d.level;
                if (normLevel < 0.0f) {
                    normLevel = std::max(0.0f, (normLevel + 100.0f) / 100.0f);
                }
                normLevel = std::clamp(normLevel, 0.0f, 2.0f);

                gramsci::Color col = c_lobe;
                if (color_by == 0) {
                    const int grp = std::max(0, d.group);
                    const float hue = distinct_mode
                        ? std::fmod(static_cast<float>(grp) * 0.61803398875f, 1.0f)
                        : std::fmod(static_cast<float>(grp) / static_cast<float>(std::max(1, num_groups)), 1.0f);
                    col = gramsci::Color::fromHSB(hue, 0.90f, 1.0f);
                } else if (color_by == 1) {
                    const float lv = std::clamp(normLevel, 0.0f, 1.0f);
                    col = gramsci::Color::fromHSB(0.66f * (1.0f - lv), 0.95f, 1.0f);
                }

                const float sClamped = std::clamp(d.strength, 0.0f, 1.0f);
                const float alpha = (0.28f + 0.67f * sClamped) * ageFactor;
                const float size = std::min(
                    std::min(G.w, G.h) * 0.42f,
                    (5.0f + normLevel * 22.0f) * (0.4f + 0.6f * ageFactor));

                if (halo_mode) {
                    g.setColor(col.withAlpha(alpha * 0.42f));
                    g.fillEllipse(x - size * 0.7f, y - size * 0.7f, size * 1.4f, size * 1.4f);
                    g.setColor(col.withAlpha(alpha));
                    g.fillEllipse(x - size * 0.4f, y - size * 0.4f, size * 0.8f, size * 0.8f);
                } else {
                    const float dsz = std::max(4.0f, size * 0.65f);
                    g.setColor(col.withAlpha(alpha));
                    g.fillEllipse(x - dsz * 0.5f, y - dsz * 0.5f, dsz, dsz);
                }
            }
        }
    }

    void mousePressed(float x, float y, int, int) {
        if (mouse_mode) spawnFromMouse(x, y);
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (mouse_mode) spawnFromMouse(x, y);
    }

    // Input list: <group> <angle_deg> <strength> [<level> [<freq> [<spread_deg>]]]
    void onList(int, int argc, t_atom* argv) {
        if (argc < 3) return;
        if (argv[0].a_type != A_FLOAT || argv[1].a_type != A_FLOAT || argv[2].a_type != A_FLOAT) return;

        Detection d;
        d.group      = static_cast<int>(atom_getfloat(&argv[0]));
        d.angle_deg  = atom_getfloat(&argv[1]);
        d.strength   = atom_getfloat(&argv[2]);
        d.has_level  = (argc >= 4 && argv[3].a_type == A_FLOAT);
        d.level      = d.has_level ? atom_getfloat(&argv[3]) : 0.75f;
        d.freq       = (argc >= 5 && argv[4].a_type == A_FLOAT) ? atom_getfloat(&argv[4]) : 0.0f;
        d.spread_deg = (argc >= 6 && argv[5].a_type == A_FLOAT) ? std::clamp(atom_getfloat(&argv[5]), 2.0f, 180.0f) : -1.0f;
        d.age        = 0;

        if (!std::isfinite(d.angle_deg) || !std::isfinite(d.strength) || !std::isfinite(d.level)) return;
        pushDetection(d);
        repaint(gramsci::LAYER_MAIN);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "clear") {
            detections.clear();
            std::fill(bins.begin(), bins.end(), 0.0f);
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        bool bgChanged = false;
        if (setParam(sel, argc, argv, bgChanged)) {
            if (active()) arm();
            repaint(bgChanged ? gramsci::LAYER_ALL : gramsci::LAYER_MAIN);
        }
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv, bool& bgChanged) {
        using gramsci::Color;
        if (argc < 1) return false;
        const bool isSym = (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol != nullptr);
        const std::string sym = isSym ? argv[0].a_w.w_symbol->s_name : "";
        const float v = atom_getfloat(&argv[0]);

        if (sel == "mode") {
            mode = isSym ? parseModeSym(sym, mode) : std::clamp(static_cast<int>(v), 0, 2);
        } else if (sel == "lobemode") {
            lobe_mode = isSym ? parseLobeModeSym(sym, lobe_mode) : std::clamp(static_cast<int>(v), 0, 2);
            rebuildBins();
        } else if (sel == "colorby" || sel == "color") {
            color_by = isSym ? parseColorBySym(sym, color_by) : std::clamp(static_cast<int>(v), 0, 2);
        } else if (sel == "num" || sel == "groups" || sel == "bands") {
            num_groups = std::clamp(static_cast<int>(v), 1, kMaxGroups);
        } else if (sel == "distinct") {
            distinct_mode = (v != 0.0f);
        } else if (sel == "cw") {
            cw_mode = (v != 0.0f);
            bgChanged = true;
        } else if (sel == "halo") {
            halo_mode = (v != 0.0f);
        } else if (sel == "mouse") {
            mouse_mode = (v != 0.0f);
        } else if (sel == "labels") {
            show_labels = (v != 0.0f);
            bgChanged = true;
        } else if (sel == "gain") {
            gain = std::max(0.0f, v);
        } else if (sel == "maxage") {
            max_age = std::clamp(static_cast<int>(v), 0, 10000);
        } else if (sel == "bins") {
            num_bins = std::clamp(static_cast<int>(v), 4, 360);
            rebuildBins();
        } else if (sel == "spread") {
            spread_deg = std::clamp(v, 2.0f, 180.0f);
            rebuildBins();
        } else if (sel == "focus") {
            focus_amt = std::clamp(v, 0.0f, 0.9f);
            rebuildBins();
        } else if (sel == "levelweight") {
            level_weight = std::clamp(v, 0.0f, 1.0f);
            rebuildBins();
        } else if (sel == "decay") {
            decay_rate = std::clamp(v, 0.0f, 1.0f);
        } else if (sel == "guifps" || sel == "fps") {
            const float f = std::clamp(v, 1.0f, 120.0f);
            setGuiFps(f);
            tick_ms = 1000.0f / f;
        } else if (sel == "dark") {
            applyTheme(v != 0.0f);
            clearThemeName();
            bgChanged = true;
        } else if (sel == "bgcolor" || sel == "bg") {
            c_bg = Color::fromParam(argc, argv, c_bg);
            bgChanged = true;
        } else if (sel == "gridcolor" || sel == "grid") {
            c_grid = Color::fromParam(argc, argv, c_grid);
            bgChanged = true;
        } else if (sel == "lobecolor" || sel == "lobe") {
            c_lobe = Color::fromParam(argc, argv, c_lobe);
        } else if (sel == "textcolor" || sel == "text") {
            c_text = Color::fromParam(argc, argv, c_text);
            bgChanged = true;
        } else {
            return false;
        }
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addCombo("Display mode", "mode", mode, {"dots", "lobe", "both"});
        b.addCombo("Lobe mode", "lobemode", lobe_mode, {"adaptive", "uniform", "histogram"});
        b.addCombo("Dot color", "colorby", color_by, {"group", "level", "accent"});
        b.addInt("Groups", "num", num_groups, 1, kMaxGroups);
        b.addBool("Distinct hues", "distinct", distinct_mode);
        b.addBool("Clockwise angles", "cw", cw_mode);
        b.addFloat("Distance gain", "gain", gain, 0.0f, 100.0f);
        b.addInt("Max age (frames, 0=inf)", "maxage", max_age, 0, 10000);
        b.addInt("Lobe bins", "bins", num_bins, 4, 360);
        b.addFloat("Lobe spread (deg)", "spread", spread_deg, 2.0f, 180.0f);
        b.addFloat("Lobe focus", "focus", focus_amt, 0.0f, 0.9f);
        b.addFloat("Lobe level weight", "levelweight", level_weight, 0.0f, 1.0f);
        b.addFloat("Lobe decay", "decay", decay_rate, 0.0f, 1.0f);
        b.addBool("Dot halo", "halo", halo_mode);
        b.addBool("Mouse input", "mouse", mouse_mode);
        b.addFloat("Redraw rate (fps)", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark_mode);
        b.addBool("Angle labels", "labels", show_labels);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Grid", "gridcolor", c_grid.toHex().c_str());
        b.addColor("Lobe", "lobecolor", c_lobe.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        bool bgChanged = false;
        if (setParam(method, argc, argv, bgChanged)) {
            if (active()) arm();
            repaint(gramsci::LAYER_ALL);
        }
    }

private:
    void stampDetectionToBins(const Detection& d, float ageDecay = 1.0f) {
        if (bins.empty()) return;
        float wrapped = std::fmod(d.angle_deg, 360.0f);
        if (wrapped < 0.0f) wrapped += 360.0f;
        const float step = 360.0f / static_cast<float>(num_bins);
        const int centerBin = static_cast<int>(std::floor((wrapped + step * 0.5f) / step)) % num_bins;

        float normLv = 1.0f;
        if (d.has_level) {
            normLv = (d.level < 0.0f) ? std::max(0.0f, (d.level + 100.0f) / 100.0f) : d.level;
            normLv = std::clamp(normLv, 0.0f, 1.5f);
        }
        const bool useLv = d.has_level && (lobe_mode != 1);
        const float lvFactor = useLv ? (1.0f + level_weight * (normLv - 1.0f)) : 1.0f;
        const float lobeReach = std::max(0.0f, d.strength * std::max(0.0f, lvFactor)) * ageDecay;

        if (lobe_mode == 2) {
            bins[static_cast<size_t>(centerBin)] = std::max(bins[static_cast<size_t>(centerBin)], lobeReach);
            return;
        }

        const float sClamped = std::clamp(d.strength, 0.0f, 1.0f);
        const float baseSpread = (d.spread_deg > 0.0f) ? d.spread_deg : spread_deg;
        const float effFocus = (lobe_mode == 0) ? focus_amt : 0.0f;
        const float halfSpanDeg = std::clamp(
            baseSpread * (1.0f + effFocus * (1.0f - 2.0f * sClamped)),
            std::max(step, 2.0f), 180.0f);

        const int radiusBins = std::min(num_bins / 2, static_cast<int>(std::ceil(halfSpanDeg / step)));
        for (int off = -radiusBins; off <= radiusBins; ++off) {
            const int bIdx = (centerBin + off % num_bins + num_bins) % num_bins;
            const float bDeg = static_cast<float>(bIdx) * step;
            float diff = std::fabs(wrapped - bDeg);
            if (diff > 180.0f) diff = 360.0f - diff;
            if (diff < halfSpanDeg) {
                const float w = std::cos(1.5707963267948966f * diff / halfSpanDeg);
                bins[static_cast<size_t>(bIdx)] = std::max(bins[static_cast<size_t>(bIdx)], lobeReach * w);
            }
        }
    }

    void rebuildBins() {
        bins.assign(static_cast<size_t>(num_bins), 0.0f);
        for (const auto& d : detections) {
            const float ageDecay = (decay_rate < 1.0f && d.age > 0)
                ? std::pow(decay_rate, static_cast<float>(d.age))
                : 1.0f;
            if (ageDecay > 0.001f) stampDetectionToBins(d, ageDecay);
        }
    }

    void pushDetection(const Detection& d) {
        if (detections.size() >= kMaxDetections) {
            detections.erase(detections.begin());
        }
        detections.push_back(d);
        stampDetectionToBins(d, 1.0f);
        if (active()) arm();
    }

    void spawnFromMouse(float x, float y) {
        const Geo G = geometry();
        const float dx = cw_mode ? (x - G.cx) : (G.cx - x);
        const float dy = G.cy - y;
        const float dist = std::hypot(dx, dy);
        const float strength = std::clamp(dist / std::max(1.0f, G.r), 0.0f, 1.0f);
        const float angleDeg = std::atan2(dx, dy) * kRadToDeg;

        Detection d;
        d.group     = (click_group_counter++) % std::max(1, num_groups);
        d.angle_deg = angleDeg;
        d.strength  = strength;
        d.level     = 0.5f + 0.5f * strength;
        d.age       = 0;
        pushDetection(d);

        t_atom out[2];
        SETFLOAT(&out[0], angleDeg);
        SETFLOAT(&out[1], strength);
        outletList(0, 2, out);
        repaint(gramsci::LAYER_MAIN);
    }

    bool active() const {
        if (max_age > 0 && !detections.empty()) return true;
        if (decay_rate < 1.0f) {
            for (float b : bins) {
                if (b > 0.001f) return true;
            }
        }
        return false;
    }

    void arm() {
        if (!tick_running) {
            tick_running = true;
            clock_delay(tick_clock, static_cast<double>(tick_ms));
        }
    }

    static void onTick(GrRadar* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->tick_running = false;

        if (self->max_age > 0) {
            for (size_t i = 0; i < self->detections.size();) {
                if (++self->detections[i].age > self->max_age) {
                    self->detections.erase(self->detections.begin() + static_cast<long>(i));
                } else {
                    ++i;
                }
            }
        }
        if (self->decay_rate < 1.0f) {
            for (float& b : self->bins) {
                b = (b * self->decay_rate < 0.001f) ? 0.0f : (b * self->decay_rate);
            }
        }

        self->repaint(gramsci::LAYER_MAIN);
        if (self->active()) self->arm();
    }
};

extern "C" void setup_gr0x2eradar(void) {
    GrRadar::registerClass("gr.radar");
}
