/**
 * @file filter_ctl.cpp
 * @brief gr.filter_ctl: graphical editor of cascaded biquad filters for [biquad~] (control only, no audio)
 *
 * Up to 24 bands, each one with type, frequency, gain, Q and on/off. The graph shows the response of the whole
 * cascade (magnitude or phase); every band has a numbered handle on its own curve:
 *  - drag a handle: frequency (x) and gain or Q (y); Shift: Q only
 *  - the selected band shows its bandwidth as a selection (as in gr.buf~): drag one edge to move that edge alone (the
 *    other one stays: frequency and Q change together); Shift + drag inside it moves the band, keeping its width
 *  - click inside the bandwidth of another band: selects it
 *  - drag empty space: moves the selected band relatively (no jumps); double click: new peak band
 *  - double click a handle: bypass; Alt+click: remove
 * A bottom bar (the transport bar scheme of gr.buf~) selects the band and edits its values.
 * A display mode draws coefficients received from elsewhere.
 *
 * Coefficients follow the order of [biquad~]: fb1 fb2 ff1 ff2 ff3.
 */

#include "gramsci.hpp"
#include "gr_transport.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kMaxBands = 24;
constexpr float kMinQ = 0.05f, kMaxQ = 100.0f;
constexpr float kMaxGain = 60.0f;
constexpr float kDefaultQ = 0.707f;
constexpr float kMinFreq = 5.0f;   // lower, extreme gain and Q reach the single precision limit of [biquad~]

enum class FType { Lowpass, Highpass, Bandpass, Resonant, Bandstop, Peak, Lowshelf, Highshelf, Allpass };
constexpr int kNumTypes = 9;
const char* const kTypeNames[kNumTypes] = {"lowpass", "highpass", "bandpass", "resonant", "bandstop",
                                           "peak", "lowshelf", "highshelf", "allpass"};

bool parseType(const std::string& s, FType& out) {
    for (int i = 0; i < kNumTypes; ++i)
        if (s == kTypeNames[i]) { out = static_cast<FType>(i); return true; }
    if (s == "notch") { out = FType::Bandstop; return true; }
    if (s == "eq") { out = FType::Peak; return true; }
    return false;
}

struct Band {
    FType type = FType::Peak;
    float freq = 1000.0f;
    float gain = 0.0f;
    float q = kDefaultQ;
    bool on = true;
};

// y[n] = ff1 w[n] + ff2 w[n-1] + ff3 w[n-2],  w[n] = x[n] + fb1 w[n-1] + fb2 w[n-2]
struct Coefs {
    double fb1 = 0.0, fb2 = 0.0, ff1 = 1.0, ff2 = 0.0, ff3 = 0.0;
};

// Audio EQ cookbook (R. Bristow-Johnson). "resonant" is the band pass with constant skirt gain (peak = Q).
// The gain of the types without a gain stage of their own scales the output.
Coefs design(const Band& band, double sr) {
    Coefs c;
    if (!band.on) return c;
    const double f = std::clamp(static_cast<double>(band.freq), static_cast<double>(kMinFreq), sr * 0.4999);
    const double q = std::clamp(static_cast<double>(band.q), static_cast<double>(kMinQ), static_cast<double>(kMaxQ));
    const double w = 2.0 * kPi * f / sr, cw = std::cos(w), sw = std::sin(w);
    const double alpha = sw / (2.0 * q);
    const double A = std::pow(10.0, band.gain / 40.0);
    const double lin = std::pow(10.0, band.gain / 20.0);
    double b0 = 1, b1 = 0, b2 = 0, a0 = 1 + alpha, a1 = -2 * cw, a2 = 1 - alpha;
    switch (band.type) {
        case FType::Lowpass:  b0 = (1 - cw) * 0.5; b1 = 1 - cw;    b2 = b0; break;
        case FType::Highpass: b0 = (1 + cw) * 0.5; b1 = -(1 + cw); b2 = b0; break;
        case FType::Bandpass: b0 = alpha;          b1 = 0;         b2 = -alpha; break;
        case FType::Resonant: b0 = sw * 0.5;       b1 = 0;         b2 = -sw * 0.5; break;
        case FType::Bandstop: b0 = 1;              b1 = -2 * cw;   b2 = 1; break;
        case FType::Allpass:  b0 = 1 - alpha;      b1 = -2 * cw;   b2 = 1 + alpha; break;
        case FType::Peak:
            b0 = 1 + alpha * A; b1 = -2 * cw; b2 = 1 - alpha * A;
            a0 = 1 + alpha / A; a2 = 1 - alpha / A;
            break;
        case FType::Lowshelf:
        case FType::Highshelf: {
            const double s = band.type == FType::Lowshelf ? 1.0 : -1.0;   // the high shelf mirrors the low one
            const double r = 2.0 * std::sqrt(A) * alpha;
            b0 = A * ((A + 1) - s * (A - 1) * cw + r);
            b1 = s * 2 * A * ((A - 1) - s * (A + 1) * cw);
            b2 = A * ((A + 1) - s * (A - 1) * cw - r);
            a0 = (A + 1) + s * (A - 1) * cw + r;
            a1 = -s * 2 * ((A - 1) + s * (A + 1) * cw);
            a2 = (A + 1) + s * (A - 1) * cw - r;
            break;
        }
    }
    const bool own_gain = band.type == FType::Peak || band.type == FType::Lowshelf || band.type == FType::Highshelf;
    const double k = own_gain ? 1.0 : lin;
    c.fb1 = -a1 / a0;
    c.fb2 = -a2 / a0;
    c.ff1 = k * b0 / a0;
    c.ff2 = k * b1 / a0;
    c.ff3 = k * b2 / a0;
    return c;
}

std::complex<double> responseOf(const Coefs& c, double w) {
    const std::complex<double> z1 = std::polar(1.0, -w), z2 = std::polar(1.0, -2.0 * w);
    const std::complex<double> num = c.ff1 + c.ff2 * z1 + c.ff3 * z2;
    const std::complex<double> den = 1.0 - c.fb1 * z1 - c.fb2 * z2;
    if (std::abs(den) < 1e-18) return {1e9, 0.0};
    return num / den;
}

std::string formatFreq(float f) {
    char b[32];
    if (f >= 10000.0f) std::snprintf(b, sizeof b, "%.1fk", f / 1000.0f);
    else if (f >= 1000.0f) std::snprintf(b, sizeof b, "%.2fk", f / 1000.0f);
    else if (f >= 100.0f) std::snprintf(b, sizeof b, "%.0f", f);
    else std::snprintf(b, sizeof b, "%.1f", f);
    return b;
}

std::string tickLabel(float f) {
    char b[32];
    if (f >= 1000.0f) std::snprintf(b, sizeof b, "%gk", f / 1000.0f);
    else std::snprintf(b, sizeof b, "%g", f);
    return b;
}

}  // namespace

class GrFilterCtl : public gramsci::Object<GrFilterCtl> {
public:
    using Color = gramsci::Color;

    enum OutletIdx { OutCascade = 0, OutBand = 1, OutInfo = 2 };
    enum class Drag { None, Node, NodeQ, EdgeLo, EdgeHi, Window, Relative, Freq, Gain, Q };
    enum class Item { None, BandPrev, BandNext, Power, TypePrev, TypeName, TypeNext, Freq, Gain, Q, Add, Remove };
    struct Slot { Item id; float x, w; };
    struct Lay {
        float px, py, pw, ph;       // plot
        float headerH, barY, barH;  // 0 = hidden
    };

    std::vector<Band> bands{Band{}};
    std::vector<Band> initial_bands{Band{}};
    std::vector<Coefs> external;    // display mode: coefficients received from elsewhere
    bool display_mode = false;
    int selected = 0;

    float db_range = 24.0f;
    float f_lo = 20.0f, f_hi = 20000.0f;
    bool log_freq = true;
    bool db_scale = true;           // false: linear amplitude
    bool phase_view = false;
    bool show_header = true;
    bool expanded = true;
    int expanded_h = 0;
    bool show_bar = true;
    bool dark_theme = true;
    float sr_override = 0.0f;       // 0: follow Pd
    double sr = 48000.0;            // cached on Pd's thread (the drawing thread reads it)
    float fps = 30.0f;
    std::string label = "gr.filter_ctl";
    std::string declared_spec;      // "Filters" property as last shown (an unchanged field must not undo edits)

    Drag drag = Drag::None;
    Band drag_start;
    float press_x = 0.0f, press_y = 0.0f;
    float drag_factor = 1.0f;
    int hover = -1;
    int hover_edge = 0;                // 1: low edge of the selected band under the mouse, 2: high edge
    std::chrono::steady_clock::time_point last_click{};
    float last_click_x = -100.0f, last_click_y = -100.0f;

    t_clock* output_clock = nullptr;   // outputs requested by the properties panel, sent from the scheduler
    int pending_clear = 0;             // band count before a property change removed bands

    Color c_bg, c_header, c_border, c_grid, c_curve, c_node, c_on_node, c_hl, c_text, c_on;
    Color c_bar{0, 0, 0};
    Color c_bar_ink{150, 160, 180};

    ~GrFilterCtl() {
        if (output_clock) clock_free(output_clock);
    }

    // ------------------------------------------------------------------ colors
    static bool alike(const Color& a, const Color& b) {
        const int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
        return dr * dr + dg * dg + db * db < 60 * 60;
    }

    void applyPalette(bool dark) {
        c_bar = Color(0, 0, 0);
        c_bar_ink = Color(150, 160, 180);
        if (dark) {
            c_bg = Color(30, 34, 44);      c_header = Color(24, 27, 35);   c_border = Color(55, 62, 78);
            c_grid = Color(58, 66, 84);    c_curve = Color(111, 143, 224); c_node = Color(111, 143, 224);
            c_on_node = Color(16, 18, 26); c_hl = Color(245, 195, 60);     c_text = Color(150, 160, 180);
            c_on = Color(60, 195, 120);
        } else {
            c_bg = Color(240, 242, 246);   c_header = Color(228, 231, 238); c_border = Color(195, 200, 210);
            c_grid = Color(200, 206, 218); c_curve = Color(60, 95, 190);    c_node = Color(60, 95, 190);
            c_on_node = Color(255, 255, 255); c_hl = Color(215, 140, 20);   c_text = Color(80, 90, 110);
            c_on = Color(40, 165, 90);
        }
    }

    void onTheme(const gramsci::theme::Theme& t) {
        const gramsci::transport::Look look = gramsci::transport::lookFrom(t);
        dark_theme = t.dark();
        c_bg = t.well;
        c_header = t.surface;
        c_border = t.border;
        c_grid = t.grid;
        c_curve = t.graph;
        c_node = t.graph;
        c_on_node = gramsci::theme::contrastInk(t.graph);
        c_hl = alike(t.led, t.graph) ? t.text : t.led;
        c_text = t.text;
        c_on = look.play;
        c_bar = look.bar;
        c_bar_ink = look.icon;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        refreshSr();
        sr_override = std::max(0.0f, p.getFloat("sr", 0.0f));
        refreshSr();

        std::vector<gramsci::AtomValue> spec = p.getValues("filters filter");
        if (spec.empty() && p.positionalCount() > 0 && p.positional()[0].is_symbol) spec = p.positional();
        int count = static_cast<int>(p.getFloat("bands nbands", 0.0f));
        if (count <= 0 && p.positionalCount() > 0 && !p.positional()[0].is_symbol)
            count = static_cast<int>(p.positional()[0].f);
        std::vector<Band> parsed;
        if (!spec.empty() && parseBands(spec, parsed)) bands = parsed;
        else if (count > 0) bands = spread(std::min(count, kMaxBands));
        initial_bands = bands;
        selected = std::clamp(static_cast<int>(p.getFloat("select", 0.0f)), 0, bandCount() - 1);

        setRange(p.getFloat("range dbrange", 24.0f));
        const auto fr = p.getFloatList("freqrange");
        if (fr.size() >= 2) setFreqRange(fr[0], fr[1]);
        log_freq = p.getBool("logfreq", true);
        db_scale = p.getBool("dbscale", true);
        phase_view = p.getBool("phase", false);
        show_header = p.getBool("header", true);
        show_bar = p.getBool("bar", true);
        label = p.getText("label", label);
        fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);

        const float sz = p.getFloat("size", 0.0f);
        setSize(p.getFloat("width w", sz > 0.0f ? sz : 460.0f), p.getFloat("height h", sz > 0.0f ? sz : 200.0f));
        expanded = !p.getBool("collapsed", false);
        expanded_h = std::max(height(), 80);
        if (!expanded && show_header) setSize(width(), 17);
        setResizable(true, 120, 17, false);

        dark_theme = p.getBool("dark", true) && !p.getBool("light", false);
        applyPalette(dark_theme);
        useTheme(p);
        // explicit colors win over the theme
        c_bg = colorArg(p, "bgcolor bg", c_bg);
        c_curve = colorArg(p, "curvecolor accent", c_curve);
        c_node = colorArg(p, "nodecolor accent", c_node);
        c_hl = colorArg(p, "hlcolor", c_hl);
        c_text = colorArg(p, "textcolor", c_text);
        c_grid = colorArg(p, "gridcolor", c_grid);

        output_clock = clock_new(this, reinterpret_cast<t_method>(&GrFilterCtl::onOutputClock));
        createInlets(4);
        createOutlets(3);
    }

    // ------------------------------------------------------------------ model
    int bandCount() const { return static_cast<int>(bands.size()); }
    Band& current() { return bands[static_cast<size_t>(selected)]; }
    const Band& current() const { return bands[static_cast<size_t>(selected)]; }

    void refreshSr() {
        if (sr_override > 0.0f) sr = sr_override;
        else sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 48000.0;
    }

    static Band clamped(Band b) {
        b.freq = std::clamp(b.freq, kMinFreq, 384000.0f);
        b.gain = std::clamp(b.gain, -kMaxGain, kMaxGain);
        b.q = std::clamp(b.q, kMinQ, kMaxQ);
        return b;
    }

    // `n` flat peak bands, evenly spaced in octaves
    static std::vector<Band> spread(int n) {
        std::vector<Band> v(static_cast<size_t>(std::clamp(n, 1, kMaxBands)));
        for (size_t i = 0; i < v.size(); ++i)
            v[i].freq = v.size() == 1 ? 1000.0f
                                      : std::round(100.0f * std::pow(80.0f, static_cast<float>(i) / static_cast<float>(v.size() - 1)));
        return v;
    }

    // <type> [freq [gain [q]]] [on|off] ...
    bool parseBands(const std::vector<gramsci::AtomValue>& in, std::vector<Band>& out) {
        out.clear();
        size_t i = 0;
        while (i < in.size()) {
            Band b;
            if (!in[i].is_symbol || !parseType(in[i].raw, b.type)) {
                pd_error(this, "gr.filter_ctl: unknown filter type '%s'", in[i].raw.c_str());
                return false;
            }
            ++i;
            float* fields[3] = {&b.freq, &b.gain, &b.q};
            for (int k = 0; k < 3 && i < in.size() && !in[i].is_symbol; ++k) *fields[k] = in[i++].f;
            if (i < in.size() && in[i].is_symbol && (in[i].raw == "on" || in[i].raw == "off")) b.on = in[i++].raw == "on";
            if (static_cast<int>(out.size()) >= kMaxBands) {
                pd_error(this, "gr.filter_ctl: at most %d bands", kMaxBands);
                break;
            }
            out.push_back(clamped(b));
        }
        return !out.empty();
    }

    std::string specText() const {
        std::string s;
        char buf[128];
        for (const auto& b : bands) {
            std::snprintf(buf, sizeof buf, "%s%s %g %g %g%s", s.empty() ? "" : " ", kTypeNames[static_cast<int>(b.type)],
                          static_cast<double>(b.freq), static_cast<double>(b.gain), static_cast<double>(b.q),
                          b.on ? "" : " off");
            s += buf;
        }
        return s;
    }

    void setRange(float r) { db_range = std::clamp(r, 3.0f, 120.0f); }

    void setFreqRange(float lo, float hi) {
        if (hi < lo) std::swap(lo, hi);
        f_lo = std::clamp(lo, 0.0f, 192000.0f);
        f_hi = std::clamp(hi, f_lo + 10.0f, 384000.0f);
    }

    // ------------------------------------------------------------------ output
    static void coefAtoms(const Coefs& c, t_atom* a) {
        SETFLOAT(&a[0], static_cast<t_float>(c.fb1));
        SETFLOAT(&a[1], static_cast<t_float>(c.fb2));
        SETFLOAT(&a[2], static_cast<t_float>(c.ff1));
        SETFLOAT(&a[3], static_cast<t_float>(c.ff2));
        SETFLOAT(&a[4], static_cast<t_float>(c.ff3));
    }

    // middle outlet: <band> + 5 coefficients (a band that no longer exists is sent as a wire)
    void emitBand(int i) {
        t_atom a[6];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        coefAtoms(i < bandCount() ? design(bands[static_cast<size_t>(i)], sr) : Coefs{}, a + 1);
        outletList(OutBand, 6, a);
    }

    // left outlet: the whole cascade, 5 coefficients per band
    void emitCascade() {
        std::vector<t_atom> a;
        const size_t n = display_mode ? external.size() : bands.size();
        a.resize(n * 5);
        for (size_t i = 0; i < n; ++i) coefAtoms(display_mode ? external[i] : design(bands[i], sr), a.data() + i * 5);
        if (!a.empty()) outletList(OutCascade, static_cast<int>(a.size()), a.data());
    }

    void emitBandInfo(int i) {
        if (i < 0 || i >= bandCount()) return;
        const Band b = bands[static_cast<size_t>(i)];
        t_atom a[6];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETSYMBOL(&a[1], gensym(kTypeNames[static_cast<int>(b.type)]));
        SETFLOAT(&a[2], b.freq);
        SETFLOAT(&a[3], b.gain);
        SETFLOAT(&a[4], b.q);
        SETFLOAT(&a[5], b.on ? 1.0f : 0.0f);
        outletAnything(OutInfo, gensym("band"), 6, a);
    }

    void emitSelect() {
        t_atom a;
        SETFLOAT(&a, static_cast<t_float>(selected));
        outletAnything(OutInfo, gensym("select"), 1, &a);
    }

    // everything, right to left; `upto` also clears the bands above the current count
    void emitAll(int upto = 0) {
        if (display_mode) {
            emitCascade();
            return;
        }
        const int n = std::max(bandCount(), upto);
        for (int i = 0; i < n; ++i) emitBand(i);
        emitCascade();
    }

    void bandChanged(int i, bool output) {
        display_mode = false;
        repaint(gramsci::LAYER_MAIN);
        if (!output) return;
        emitBandInfo(i);
        emitBand(i);
        emitCascade();
    }

    void listChanged(int old_count, bool output) {
        display_mode = false;
        selected = std::clamp(selected, 0, bandCount() - 1);
        hover = -1;
        repaint(gramsci::LAYER_MAIN);
        if (!output) return;
        emitSelect();
        emitAll(old_count);
    }

    void select(int i, bool output) {
        i = std::clamp(i, 0, bandCount() - 1);
        const bool changed = i != selected;
        selected = i;
        repaint(gramsci::LAYER_MAIN);
        if (output && changed) {
            emitSelect();
            emitBandInfo(selected);
        }
    }

    void modify(int i, Band b, bool output) {
        if (i < 0 || i >= bandCount()) return;
        b = clamped(b);
        Band& old = bands[static_cast<size_t>(i)];
        if (!display_mode && b.type == old.type && b.freq == old.freq && b.gain == old.gain && b.q == old.q && b.on == old.on)
            return;
        old = b;
        bandChanged(i, output);
    }

    void addBand(const Band& b, bool output) {
        if (bandCount() >= kMaxBands) {
            pd_error(this, "gr.filter_ctl: at most %d bands", kMaxBands);
            return;
        }
        const int old = bandCount();
        bands.push_back(clamped(b));
        selected = bandCount() - 1;
        listChanged(old, output);
    }

    void removeBand(int i, bool output) {
        if (bandCount() <= 1 || i < 0 || i >= bandCount()) return;
        const int old = bandCount();
        bands.erase(bands.begin() + i);
        if (selected > i) --selected;
        listChanged(old, output);
    }

    void setBandCount(int n, bool output) {
        n = std::clamp(n, 1, kMaxBands);
        const int old = bandCount();
        if (n == old) return;
        if (n < old) bands.resize(static_cast<size_t>(n));
        else {
            const std::vector<Band> fill = spread(n);
            for (int i = old; i < n; ++i) bands.push_back(fill[static_cast<size_t>(i)]);
        }
        listChanged(old, output);
    }

    // ------------------------------------------------------------------ geometry
    void setExpanded(bool exp) {
        if (!show_header) exp = true;
        if (expanded == exp) return;
        if (!exp) expanded_h = std::max(height(), 80);
        expanded = exp;
        setSize(width(), exp ? std::max(expanded_h, 80) : 17);
        repaint(gramsci::LAYER_ALL);
    }

    Lay lay() const {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        Lay L;
        L.headerH = (!expanded || (show_header && H >= 80.0f)) ? 17.0f : 0.0f;
        L.barH = (expanded && show_bar && !display_mode && H >= 100.0f) ? 22.0f : 0.0f;
        L.barY = H - L.barH - 1.0f;
        L.px = 6.0f;
        L.pw = std::max(10.0f, W - 12.0f);
        L.py = L.headerH > 0.0f ? L.headerH + 3.0f : 4.0f;
        const float bottom = L.barH > 0.0f ? L.barY - 3.0f : H - 4.0f;
        L.ph = std::max(10.0f, bottom - L.py);
        return L;
    }

    float loFreq() const { return log_freq ? std::max(1.0f, f_lo) : f_lo; }

    float freqToX(const Lay& L, float f) const {
        const float lo = loFreq();
        const float n = log_freq ? std::log(std::max(f, 0.01f) / lo) / std::log(f_hi / lo) : (f - lo) / (f_hi - lo);
        return L.px + n * L.pw;
    }

    float xToFreq(const Lay& L, float x) const {
        const float lo = loFreq();
        const float n = (x - L.px) / L.pw;
        return log_freq ? lo * std::pow(f_hi / lo, n) : lo + n * (f_hi - lo);
    }

    // vertical position: dB (or linear amplitude) in magnitude view, degrees in phase view
    float dbToY(const Lay& L, float db) const {
        if (db_scale) return L.py + L.ph * (0.5f - db / (2.0f * db_range));
        const float top = std::pow(10.0f, db_range / 40.0f);   // unit gain stays well inside the plot
        return L.py + L.ph * (1.0f - std::pow(10.0f, db / 20.0f) / top);
    }

    float yToDb(const Lay& L, float y) const {
        const float n = (y - L.py) / L.ph;
        if (db_scale) return (0.5f - n) * 2.0f * db_range;
        const float top = std::pow(10.0f, db_range / 40.0f);
        return 20.0f * std::log10(std::max(1e-4f, (1.0f - n) * top));
    }

    // divisions of a linear frequency axis, at multiples of 1, 2 or 5
    std::vector<float> linearTicks() const {
        const float raw = (f_hi - f_lo) / 5.0f, dec = std::pow(10.0f, std::floor(std::log10(raw)));
        const float step = dec * (raw / dec < 1.5f ? 1.0f : raw / dec < 3.5f ? 2.0f : raw / dec < 7.5f ? 5.0f : 10.0f);
        std::vector<float> v;
        for (float k = std::ceil(f_lo / step); k * step <= f_hi; k += 1.0f) v.push_back(k * step);
        return v;
    }

    static float degToY(const Lay& L, float deg) { return L.py + L.ph * (0.5f - deg / 360.0f); }

    // level of the band's own curve at its frequency: where its handle sits
    static float nodeDb(const Band& b) {
        switch (b.type) {
            case FType::Lowpass:
            case FType::Highpass:
            case FType::Resonant: return b.gain + 20.0f * std::log10(std::max(b.q, kMinQ));
            case FType::Lowshelf:
            case FType::Highshelf: return b.gain * 0.5f;
            default: return b.gain;
        }
    }

    void nodePos(const Lay& L, int i, float& x, float& y) const {
        const Band& b = bands[static_cast<size_t>(i)];
        x = std::clamp(freqToX(L, b.freq), L.px, L.px + L.pw);
        if (phase_view) {
            Band on = b;
            on.on = true;
            const double w = 2.0 * kPi * std::min(static_cast<double>(b.freq), sr * 0.4999) / sr;
            y = degToY(L, static_cast<float>(std::arg(responseOf(design(on, sr), w)) * 180.0 / kPi));
        } else {
            y = dbToY(L, nodeDb(b));
        }
        y = std::clamp(y, L.py, L.py + L.ph);
    }

    int hitNode(const Lay& L, float x, float y) const {
        int best = -1;
        float bd = 9.0f * 9.0f;
        for (int i = 0; i < bandCount(); ++i) {
            float nx, ny;
            nodePos(L, i, nx, ny);
            float d = (x - nx) * (x - nx) + (y - ny) * (y - ny);
            if (i == selected) d *= 0.6f;   // the selected handle wins where handles overlap
            if (d <= bd) { bd = d; best = i; }
        }
        return best;
    }

    // bandwidth of a Q, in octaves (and back)
    static float qToOctaves(float q) { return static_cast<float>(2.0 / std::log(2.0) * std::asinh(1.0 / (2.0 * q))); }
    static float octavesToQ(float oct) { return static_cast<float>(1.0 / (2.0 * std::sinh(std::log(2.0) * 0.5 * oct))); }

    void edges(const Lay& L, float& x0, float& x1) const {
        const Band& b = current();
        const float half = std::pow(2.0f, qToOctaves(b.q) * 0.5f);
        x0 = freqToX(L, b.freq / half);
        x1 = freqToX(L, b.freq * half);
    }

    // 1: the low edge of the selected band, 2: the high edge, 0: none (as the ends of a selection in gr.buf~)
    int hitEdge(const Lay& L, float x, float y) const {
        if (y < L.py || y > L.py + L.ph) return 0;
        float x0, x1;
        edges(L, x0, x1);
        auto close = [&](float e) { return e > L.px - 1.0f && e < L.px + L.pw + 1.0f && std::abs(x - e) <= 5.0f; };
        const bool lo = close(x0), hi = close(x1);
        if (lo && hi) return std::abs(x - x0) <= std::abs(x - x1) ? 1 : 2;
        return lo ? 1 : hi ? 2 : 0;
    }

    bool insideWidth(const Lay& L, int i, float x) const {
        const Band& b = bands[static_cast<size_t>(i)];
        const float half = std::pow(2.0f, qToOctaves(b.q) * 0.5f);
        return x >= freqToX(L, b.freq / half) && x <= freqToX(L, b.freq * half);
    }

    // the band whose bandwidth holds x (the nearest centre when several do), or -1
    int bandAtX(const Lay& L, float x) const {
        int best = -1;
        float bd = 1e9f;
        for (int i = 0; i < bandCount(); ++i) {
            if (!insideWidth(L, i, x)) continue;
            const float d = std::abs(x - freqToX(L, bands[static_cast<size_t>(i)].freq));
            if (d < bd) { bd = d; best = i; }
        }
        return best;
    }

    // bar items, left to right; the ones that do not fit are left out
    std::vector<Slot> barSlots() const {
        std::vector<Slot> v;
        const float W = static_cast<float>(width());
        const float fs = 8.0f;
        float x = 6.0f;
        auto add = [&](Item id, float w) {
            v.push_back({id, x, w});
            x += w;
        };
        add(Item::BandPrev, 11.0f);
        add(Item::None, textWidth("24/24", fs) + 6.0f);   // band readout
        add(Item::BandNext, 11.0f);
        x += 7.0f;
        const float type_w = textWidth("highshelf", fs) + 6.0f;
        const float fw = textWidth("F 20.0k", fs) + 8.0f;
        const float gw = textWidth("G -60.0", fs) + 8.0f;
        const float qw = textWidth("Q 100.0", fs) + 8.0f;
        const bool power = W >= x + 20.0f + type_w + 22.0f + 6.0f + fw + gw + qw;
        if (power) { add(Item::Power, 14.0f); x += 6.0f; }
        add(Item::TypePrev, 11.0f);
        add(Item::TypeName, type_w);
        add(Item::TypeNext, 11.0f);
        x += 6.0f;
        if (x + fw <= W - 4.0f) add(Item::Freq, fw);
        if (x + gw <= W - 4.0f) add(Item::Gain, gw);
        if (x + qw <= W - 4.0f) add(Item::Q, qw);
        if (W - 42.0f >= x + 4.0f) {
            v.push_back({Item::Add, W - 38.0f, 14.0f});
            v.push_back({Item::Remove, W - 20.0f, 14.0f});
        }
        return v;
    }

    // magnitude / phase switch at the right end of the header
    float viewButtonX() const { return static_cast<float>(width()) - textWidth("phase", 7.5f) - 28.0f; }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        refreshSr();
        const Lay L = lay();
        const bool shift = (mods & 1) != 0;
        const bool alt = (mods & (isPlugDataBackend() ? 4 : 2)) != 0;
        const auto now = std::chrono::steady_clock::now();
        const bool dbl = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click).count() < 350 &&
                         std::abs(x - last_click_x) < 5.0f && std::abs(y - last_click_y) < 5.0f;
        last_click = dbl ? std::chrono::steady_clock::time_point{} : now;
        last_click_x = x;
        last_click_y = y;
        press_x = x;
        press_y = y;
        drag = Drag::None;
        drag_factor = shift ? 0.2f : 1.0f;

        if (L.headerH > 0.0f && y <= L.headerH) {
            const float W = static_cast<float>(width());
            if (!expanded || x >= W - 20.0f) {
                setExpanded(!expanded);
            } else if (x >= viewButtonX()) {
                phase_view = !phase_view;
                repaint(gramsci::LAYER_MAIN);
            }
            return;
        }
        if (display_mode) return;
        if (L.barH > 0.0f && y >= L.barY) {
            pressBar(x, dbl);
            return;
        }

        const int hit = hitNode(L, x, y);
        if (hit >= 0) {
            if (alt) {
                removeBand(hit, true);
                return;
            }
            select(hit, true);
            if (dbl) {
                Band b = current();
                b.on = !b.on;
                modify(selected, b, true);
                return;
            }
            drag = shift ? Drag::NodeQ : Drag::Node;
            drag_factor = 1.0f;
            drag_start = current();
            return;
        }
        if (const int e = hitEdge(L, x, y)) {
            drag = e == 1 ? Drag::EdgeLo : Drag::EdgeHi;
            drag_start = current();
            return;
        }
        if (shift && insideWidth(L, selected, x)) {
            drag = Drag::Window;
            drag_factor = 1.0f;
            drag_start = current();
            return;
        }
        if (!dbl && !insideWidth(L, selected, x)) {
            const int other = bandAtX(L, x);
            if (other >= 0) select(other, true);
        }
        if (dbl) {
            Band b;
            b.freq = std::clamp(xToFreq(L, x), kMinFreq, static_cast<float>(sr * 0.4999));
            b.gain = phase_view ? 0.0f : std::clamp(yToDb(L, y), -db_range, db_range);
            addBand(b, true);
        }
        drag = Drag::Relative;
        drag_start = current();
    }

    void pressBar(float x, bool dbl) {
        Item item = Item::None;
        for (const auto& s : barSlots())
            if (x >= s.x - 2.0f && x <= s.x + s.w + 1.0f && s.id != Item::None) item = s.id;
        Band b = current();
        auto cycle = [&](int step) {
            b.type = static_cast<FType>((static_cast<int>(b.type) + step + kNumTypes) % kNumTypes);
            modify(selected, b, true);
        };
        switch (item) {
            case Item::BandPrev: select((selected + bandCount() - 1) % bandCount(), true); break;
            case Item::BandNext: select((selected + 1) % bandCount(), true); break;
            case Item::Power: b.on = !b.on; modify(selected, b, true); break;
            case Item::TypePrev: cycle(-1); break;
            case Item::TypeName:
            case Item::TypeNext: cycle(1); break;
            case Item::Freq: drag = Drag::Freq; break;
            case Item::Gain:
                if (dbl) { b.gain = 0.0f; modify(selected, b, true); } else drag = Drag::Gain;
                break;
            case Item::Q:
                if (dbl) { b.q = kDefaultQ; modify(selected, b, true); } else drag = Drag::Q;
                break;
            case Item::Add: {
                Band nb;
                nb.freq = current().freq;
                addBand(nb, true);
                break;
            }
            case Item::Remove: removeBand(selected, true); break;
            case Item::None: break;
        }
        drag_start = current();
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (drag == Drag::None || display_mode) return;
        const Lay L = lay();
        const float ox = (x - press_x) * drag_factor, oy = (y - press_y) * drag_factor;
        Band b = drag_start;
        const float nyq = static_cast<float>(sr * 0.4999);
        switch (drag) {
            case Drag::Node:
            case Drag::Relative: {
                // on/off and type may change while dragging (messages): keep them
                b.on = current().on;
                b.type = current().type;
                if (ox != 0.0f) {
                    const float lo = std::min(loFreq(), drag_start.freq);
                    const float hi = std::max(std::min(f_hi, nyq), drag_start.freq);
                    b.freq = std::clamp(xToFreq(L, freqToX(L, drag_start.freq) + ox), std::max(kMinFreq, lo), hi);
                }
                if (oy != 0.0f) {
                    const float db0 = nodeDb(drag_start);
                    const float delta = yToDb(L, dbToY(L, db0) + oy) - db0;
                    switch (b.type) {
                        case FType::Peak:
                            if (!phase_view) b.gain = std::clamp(drag_start.gain + delta, -db_range, db_range);
                            else b.q = drag_start.q * std::exp(-oy * 0.02f);
                            break;
                        case FType::Lowshelf:
                        case FType::Highshelf:
                            if (!phase_view) b.gain = std::clamp(drag_start.gain + 2.0f * delta, -db_range, db_range);
                            else b.q = drag_start.q * std::exp(-oy * 0.02f);
                            break;
                        case FType::Lowpass:
                        case FType::Highpass:
                        case FType::Resonant:
                            b.q = phase_view ? drag_start.q * std::exp(-oy * 0.02f)
                                             : drag_start.q * std::pow(10.0f, delta / 20.0f);
                            break;
                        default:
                            b.q = drag_start.q * std::exp(-oy * 0.02f);
                            break;
                    }
                }
                break;
            }
            case Drag::NodeQ:
                b = current();
                b.q = drag_start.q * std::exp(-oy * 0.02f);
                break;
            case Drag::EdgeLo:
            case Drag::EdgeHi: {
                // one edge follows the mouse, the other stays where it was
                b = current();
                const float half = std::pow(2.0f, qToOctaves(drag_start.q) * 0.5f);
                const float lo0 = drag_start.freq / half, hi0 = drag_start.freq * half;
                const float f = std::clamp(xToFreq(L, x), kMinFreq, nyq);
                float lo = drag == Drag::EdgeLo ? f : lo0, hi = drag == Drag::EdgeHi ? f : hi0;
                if (hi < lo) std::swap(lo, hi);
                const float oct = std::max(0.015f, std::log2(hi / lo));
                b.freq = std::clamp(std::sqrt(lo * hi), kMinFreq, nyq);
                b.q = octavesToQ(oct);
                break;
            }
            case Drag::Window:
                b = current();
                b.freq = std::clamp(xToFreq(L, freqToX(L, drag_start.freq) + ox), kMinFreq, nyq);
                break;
            case Drag::Freq:
                b = current();
                b.freq = std::clamp(drag_start.freq * std::pow(2.0f, (ox - oy) * 0.015f), kMinFreq, nyq);
                break;
            case Drag::Gain:
                b = current();
                b.gain = std::round((drag_start.gain + (ox - oy) * 0.2f) * 10.0f) / 10.0f;
                break;
            case Drag::Q:
                b = current();
                b.q = drag_start.q * std::exp((ox - oy) * 0.015f);
                break;
            case Drag::None: break;
        }
        modify(selected, b, true);
    }

    void mouseReleased(float, float, int) {
        drag = Drag::None;
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseMoved(float x, float y, int) {
        const Lay L = lay();
        const bool out = display_mode || y < L.py || y > L.py + L.ph;
        int h = out ? -1 : hitNode(L, x, y);
        const int e = out || h >= 0 ? 0 : hitEdge(L, x, y);
        // over the bandwidth of another band: that band's own curve shows (a click selects it)
        if (h < 0 && e == 0 && !out && !insideWidth(L, selected, x)) h = bandAtX(L, x);
        if (h != hover || e != hover_edge) {
            hover = h;
            hover_edge = e;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void onResized(int, int h) {
        if (expanded && h >= 80) expanded_h = h;
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ drawing
    // horizontal sample positions: one per pixel, plus the band frequencies so that narrow peaks are not missed
    std::vector<float> sampleXs(const Lay& L) const {
        std::vector<float> xs;
        const int n = std::max(2, static_cast<int>(L.pw));
        xs.reserve(static_cast<size_t>(n) + bands.size() + 1);
        for (int i = 0; i <= n; ++i) xs.push_back(L.px + L.pw * static_cast<float>(i) / static_cast<float>(n));
        if (!display_mode)
            for (const auto& b : bands) {
                const float x = freqToX(L, b.freq);
                if (x > L.px && x < L.px + L.pw) xs.push_back(x);
            }
        std::sort(xs.begin(), xs.end());
        return xs;
    }

    // y of the response of a cascade at each sample
    std::vector<float> curveYs(const Lay& L, const std::vector<float>& xs, const std::vector<Coefs>& cs) const {
        std::vector<float> ys;
        ys.reserve(xs.size());
        for (float x : xs) {
            const double f = std::clamp(static_cast<double>(xToFreq(L, x)), 0.0, sr * 0.5);
            const double w = 2.0 * kPi * f / sr;
            std::complex<double> h{1.0, 0.0};
            for (const auto& c : cs) h *= responseOf(c, w);
            const float y = phase_view
                ? degToY(L, static_cast<float>(std::arg(h) * 180.0 / kPi))
                : dbToY(L, static_cast<float>(20.0 * std::log10(std::max(std::abs(h), 1e-9))));
            ys.push_back(std::clamp(y, L.py, L.py + L.ph));
        }
        return ys;
    }

    void strokeCurve(gramsci::Graphics& g, const Lay& L, const std::vector<float>& xs, const std::vector<float>& ys,
                     float width_px) const {
        gramsci::Path path;
        for (size_t i = 0; i < xs.size(); ++i) {
            // a phase wrap is a jump, not a line
            if (i == 0 || (phase_view && std::abs(ys[i] - ys[i - 1]) > L.ph * 0.6f)) {
                if (i > 0) { g.strokePath(path, width_px); path = gramsci::Path(); }
                path.moveTo(xs[i], ys[i]);
            } else {
                path.lineTo(xs[i], ys[i]);
            }
        }
        g.strokePath(path, width_px);
    }

    void drawGrid(gramsci::Graphics& g, const Lay& L) const {
        const float x1 = L.px + L.pw;
        // frequency lines
        if (log_freq) {
            for (float dec = 1.0f; dec <= f_hi; dec *= 10.0f) {
                for (int m : {1, 2, 5}) {
                    const float f = dec * static_cast<float>(m);
                    if (f < loFreq() || f > f_hi) continue;
                    g.setColor(c_grid.withAlpha(m == 1 ? 0.9f : 0.4f));
                    const float x = freqToX(L, f);
                    g.drawLine(x, L.py, x, L.py + L.ph, 1.0f);
                }
            }
        } else {
            g.setColor(c_grid.withAlpha(0.55f));
            for (float f : linearTicks()) {
                const float x = freqToX(L, f);
                g.drawLine(x, L.py, x, L.py + L.ph, 1.0f);
            }
        }
        // level lines
        auto level = [&](float y, bool strong) {
            if (y < L.py - 0.5f || y > L.py + L.ph + 0.5f) return;
            g.setColor(strong ? c_text.withAlpha(0.45f) : c_grid.withAlpha(0.5f));
            g.drawLine(L.px, y, x1, y, 1.0f);
        };
        if (phase_view) {
            for (int d = -180; d <= 180; d += 90) level(degToY(L, static_cast<float>(d)), d == 0);
        } else if (db_scale) {
            for (int i = -4; i <= 4; ++i) level(dbToY(L, db_range * static_cast<float>(i) * 0.25f), i == 0);
        } else {
            level(dbToY(L, 0.0f), true);
            level(dbToY(L, -6.0206f), false);
        }
    }

    void drawLevelLabels(gramsci::Graphics& g, const Lay& L) const {
        if (L.ph < 40.0f || L.pw < 100.0f) return;
        auto text = [&](float y, const char* s) {
            const float tw = textWidth(s, 7.5f);
            g.setColor(c_text.withAlpha(0.75f));
            drawTextCY(g, s, L.px + L.pw - tw - 2.0f, std::clamp(y - 5.0f, L.py + 5.0f, L.py + L.ph - 5.0f), tw + 4.0f, 7.5f);
        };
        char s[24];
        if (phase_view) {
            for (int d : {180, 90, 0, -90, -180}) {
                std::snprintf(s, sizeof s, "%d", d);
                text(degToY(L, static_cast<float>(d)), s);
            }
        } else if (db_scale) {
            for (int i = -2; i <= 2; ++i) {
                if (L.ph < 80.0f && (i == 1 || i == -1)) continue;
                const float db = db_range * static_cast<float>(i) * 0.5f;
                std::snprintf(s, sizeof s, i > 0 ? "+%g" : "%g", static_cast<double>(db));
                text(dbToY(L, db), s);
            }
        } else {
            text(dbToY(L, 0.0f), "1");
            text(dbToY(L, -6.0206f), "0.5");
        }
    }

    void drawHeader(gramsci::Graphics& g, const Lay& L) const {
        const float W = static_cast<float>(width());
        const float cy = L.headerH * 0.5f;
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, L.headerH - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, L.headerH, W - 1.0f, L.headerH, 1.0f);
        }

        std::string title = label;
        if (display_mode) title += " [display " + std::to_string(external.size()) + "]";
        else if (bandCount() > 1) title += " [" + std::to_string(bandCount()) + "]";
        // without the bar, the header carries the selected band
        if (L.barH <= 0.0f && !display_mode) {
            const Band& b = current();
            char s[96];
            std::snprintf(s, sizeof s, "  %d %s %s Hz %+.1f dB Q %.2f", selected, kTypeNames[static_cast<int>(b.type)],
                          formatFreq(b.freq).c_str(), static_cast<double>(b.gain), static_cast<double>(b.q));
            if (textWidth(title + s, 8.5f) < viewButtonX() - 14.0f) title += s;
        }
        const float title_w = textWidth(title, 8.5f);
        const float name_w = drawObjectName(g, label, 8.0f, cy, 8.5f, c_text, c_header);
        if (title.size() > label.size()) {
            g.setColor(c_text.withAlpha(0.75f));
            const std::string more = title.substr(label.size());
            drawTextCY(g, more, 8.0f + name_w, cy, textWidth(more, 8.5f) + 4.0f, 8.5f);
        }

        const char* view = phase_view ? "phase" : (db_scale ? "dB" : "amp");
        const float vw = textWidth(view, 7.5f);
        g.setColor(phase_view ? c_hl : c_text.withAlpha(0.8f));
        drawTextCY(g, view, W - vw - 24.0f, cy, vw + 4.0f, 7.5f);
        g.setColor(c_text.withAlpha(0.75f));
        const float d = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy + d, W - 11.0f, cy - d, 1.4f);
        g.drawLine(W - 11.0f, cy - d, W - 8.0f, cy + d, 1.4f);

        // frequency labels where they do not collide: decades first
        std::vector<std::pair<float, float>> used{{0.0f, 8.0f + title_w + 8.0f}, {viewButtonX() - 6.0f, W}};
        std::vector<float> ticks;
        if (log_freq) {
            for (int m : {1, 5, 2})
                for (float dec = 1.0f; dec <= f_hi; dec *= 10.0f) {
                    const float f = dec * static_cast<float>(m);
                    if (f >= loFreq() && f <= f_hi) ticks.push_back(f);
                }
        } else {
            ticks = linearTicks();
        }
        for (float f : ticks) {
            const std::string s = tickLabel(f);
            const float tw = textWidth(s, 7.5f);
            const float x = std::clamp(freqToX(L, f) - tw * 0.5f, L.px, L.px + L.pw - tw);
            bool free = true;
            for (const auto& u : used) free = free && (x + tw + 4.0f < u.first || x > u.second + 4.0f);
            if (!free) continue;
            used.push_back({x, x + tw});
            g.setColor(c_text.withAlpha(0.65f));
            drawTextCY(g, s, x, cy, tw + 4.0f, 7.5f);
        }
    }

    void drawNodes(gramsci::Graphics& g, const Lay& L) const {
        // the selected handle goes on top
        std::vector<int> order;
        for (int i = 0; i < bandCount(); ++i)
            if (i != selected) order.push_back(i);
        order.push_back(selected);
        for (int i : order) {
            const Band& b = bands[static_cast<size_t>(i)];
            float x, y;
            nodePos(L, i, x, y);
            const bool sel = i == selected;
            const float r = 6.5f;
            const Color ring = b.on ? c_node : Color::lerp(c_bg, c_text, 0.55f);
            if (i == hover) {
                g.setColor(c_hl);
                g.strokeEllipse(x - r - 2.5f, y - r - 2.5f, 2.0f * r + 5.0f, 2.0f * r + 5.0f, 1.2f);
            }
            g.setColor(sel && b.on ? c_node : c_bg);
            g.fillEllipse(x - r, y - r, 2.0f * r, 2.0f * r);
            g.setColor(sel && !b.on ? c_hl : ring);
            g.strokeEllipse(x - r, y - r, 2.0f * r, 2.0f * r, 1.3f);
            const std::string n = std::to_string(i);
            const float tw = textWidth(n, 7.5f);
            g.setColor(sel && b.on ? c_on_node : (b.on ? c_text : ring));
            drawTextCY(g, n, x - tw * 0.5f, y, tw + 4.0f, 7.5f);
        }
    }

    void drawBar(gramsci::Graphics& g, const Lay& L) const {
        const float W = static_cast<float>(width());
        g.setColor(c_bar);
        g.fillRoundedRect(1.0f, L.barY, W - 2.0f, L.barH, 5.0f);
        const Color ink = c_bar_ink;
        const Band& b = current();
        const float cy = L.barY + L.barH * 0.5f;
        const float fs = 8.0f;
        auto icon = [&](const char* name, const Slot& s, float size, const Color& col) {
            g.setColor(col);
            g.drawLucideIcon(name, s.x + (s.w - size) * 0.5f, cy - size * 0.5f, size, 1.4f, false);
        };
        auto centered = [&](const std::string& t, const Slot& s, const Color& col) {
            const float tw = textWidth(t, fs);
            g.setColor(col);
            drawTextCY(g, t, s.x + (s.w - tw) * 0.5f, cy, tw + 4.0f, fs);
        };
        // a value field as in gr.bus~: the label dim, the value lit (brighter while it is being dragged)
        auto led = [&](const char* label, const std::string& value, const Slot& s, bool active) {
            const float lw = textWidth(label, fs), vw = textWidth(value, fs);
            const float x0 = s.x + std::max(0.0f, (s.w - lw - 3.0f - vw) * 0.5f);
            g.setColor(ink.withAlpha(0.6f));
            drawTextCY(g, label, x0, cy, lw + 4.0f, fs);
            g.setColor(b.on ? c_hl.withAlpha(active ? 1.0f : 0.9f) : ink.withAlpha(0.45f));
            drawTextCY(g, value, x0 + lw + 3.0f, cy, vw + 4.0f, fs);
        };
        int readout = 0;
        for (const auto& s : barSlots()) {
            switch (s.id) {
                case Item::BandPrev:
                case Item::TypePrev: icon("chevron-left", s, 11.0f, ink.withAlpha(0.85f)); break;
                case Item::BandNext:
                case Item::TypeNext: icon("chevron-right", s, 11.0f, ink.withAlpha(0.85f)); break;
                case Item::None:
                    if (readout++ == 0)
                        centered(std::to_string(selected) + "/" + std::to_string(bandCount()), s, c_hl);
                    break;
                case Item::Power: icon("power", s, 12.0f, b.on ? c_on : ink.withAlpha(0.35f)); break;
                case Item::TypeName:
                    centered(kTypeNames[static_cast<int>(b.type)], s, b.on ? ink : ink.withAlpha(0.45f));
                    break;
                case Item::Freq: led("F", formatFreq(b.freq), s, drag == Drag::Freq); break;
                case Item::Gain: {
                    char t[24];
                    std::snprintf(t, sizeof t, "%+.1f", static_cast<double>(b.gain));
                    led("G", t, s, drag == Drag::Gain);
                    break;
                }
                case Item::Q: {
                    char t[24];
                    std::snprintf(t, sizeof t, b.q < 10.0f ? "%.2f" : "%.1f", static_cast<double>(b.q));
                    led("Q", t, s, drag == Drag::Q);
                    break;
                }
                case Item::Add:
                    icon("plus", s, 13.0f, ink.withAlpha(bandCount() < kMaxBands ? 0.85f : 0.3f));
                    break;
                case Item::Remove: icon("trash-2", s, 12.0f, ink.withAlpha(bandCount() > 1 ? 0.85f : 0.3f)); break;
            }
        }
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const Lay L = lay();

        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 6.0f);
        if (!isPlugDataBackend()) {
            g.setColor(c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
        }
        if (!expanded) {
            if (L.headerH > 0.0f) drawHeader(g, L);
            return;
        }

        drawGrid(g, L);

        std::vector<Coefs> all = external;
        if (!display_mode) {
            all.clear();
            for (const auto& b : bands) all.push_back(design(b, sr));

            // bandwidth of the selected band, drawn as the selection of gr.buf~: tinted area, lines and grab tabs
            float x0, x1;
            edges(L, x0, x1);
            const float a = std::clamp(x0, L.px, L.px + L.pw), z = std::clamp(x1, L.px, L.px + L.pw);
            if (z > a) {
                g.setColor(c_hl.withAlpha(drag == Drag::Window ? 0.2f : 0.12f));
                g.fillRect(a, L.py, z - a, L.ph);
            }
            int k = 0;
            for (const float ex : {x0, x1}) {
                ++k;
                if (ex < L.px || ex > L.px + L.pw) continue;
                const bool hot = hover_edge == k || (k == 1 && drag == Drag::EdgeLo) || (k == 2 && drag == Drag::EdgeHi);
                g.setColor(c_hl.withAlpha(hot ? 1.0f : 0.7f));
                g.drawLine(ex, L.py, ex, L.py + L.ph, hot ? 2.0f : 1.2f);
                g.fillRect(ex - 2.0f, L.py, 4.0f, 6.0f);
            }
        }

        const std::vector<float> xs = sampleXs(L);
        const std::vector<float> ys = curveYs(L, xs, all);

        // area under the cascade (in phase view, between the curve and zero)
        const float base = phase_view ? degToY(L, 0.0f) : L.py + L.ph;
        if (!phase_view) {
            gramsci::Path area;
            area.moveTo(xs.front(), base);
            for (size_t i = 0; i < xs.size(); ++i) area.lineTo(xs[i], ys[i]);
            area.lineTo(xs.back(), base);
            area.close();
            g.setColor(c_curve.withAlpha(0.18f));
            g.fillPath(area);
        }

        // own curves of the selected and the hovered band
        if (!display_mode && bandCount() > 1) {
            auto own = [&](int i, const Color& col) {
                Band b = bands[static_cast<size_t>(i)];
                b.on = true;
                g.setColor(Color::lerp(c_bg, col, 0.7f));
                strokeCurve(g, L, xs, curveYs(L, xs, {design(b, sr)}), 1.0f);
            };
            own(selected, c_text);
            if (hover >= 0 && hover < bandCount() && hover != selected) own(hover, c_hl);
        }

        g.setColor(c_curve);
        strokeCurve(g, L, xs, ys, 1.6f);

        drawLevelLabels(g, L);
        if (!display_mode) drawNodes(g, L);
        if (L.headerH > 0.0f) drawHeader(g, L);
        if (L.barH > 0.0f) drawBar(g, L);
    }

    // ------------------------------------------------------------------ messages
    static void onOutputClock(GrFilterCtl* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->refreshSr();
        const int upto = self->pending_clear;
        self->pending_clear = 0;
        self->emitAll(upto);
    }

    void onBang(int) {
        refreshSr();
        repaint(gramsci::LAYER_MAIN);
        emitAll();
    }

    void onLoadbang() {
        gramsci::StateLock lk(stateMutex());
        onBang(0);
    }

    void onFloat(int, float f) {
        refreshSr();
        Band b = current();
        b.freq = f;
        modify(selected, b, true);
    }

    // freq [gain [q]] of the selected band
    void onList(int, int argc, t_atom* argv) {
        refreshSr();
        Band b = current();
        float* fields[3] = {&b.freq, &b.gain, &b.q};
        for (int i = 0; i < argc && i < 3; ++i)
            if (argv[i].a_type == A_FLOAT) *fields[i] = atom_getfloat(&argv[i]);
        modify(selected, b, true);
    }

    // inlets 1..3: frequency, gain and Q of the selected band
    void onInlet(int idx, t_symbol*, int argc, t_atom* argv) {
        if (idx < 1 || idx > 3 || argc < 1 || argv[0].a_type != A_FLOAT) return;
        refreshSr();
        Band b = current();
        const float v = atom_getfloat(&argv[0]);
        if (idx == 1) b.freq = v;
        else if (idx == 2) b.gain = v;
        else b.q = v;
        modify(selected, b, true);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        refreshSr();
        handle(s->s_name, argc, argv, true);
    }

    void handle(const std::string& sel, int argc, t_atom* argv, bool output) {
        std::vector<gramsci::AtomValue> words;
        for (int i = 0; i < argc; ++i) words.push_back(gramsci::AtomValue::fromAtom(argv[i]));
        auto num = [&](int i, float d = 0.0f) {
            return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d;
        };
        auto flag = [&](bool now) { return argc == 0 ? !now : num(0, 1.0f) != 0.0f; };
        auto redraw = [&] { repaint(gramsci::LAYER_MAIN); };
        auto color = [&](Color& c) { c = Color::fromParam(argc, argv, c); redraw(); };

        FType type;
        if (sel == "set") {                       // any other message, without output
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && words[0].raw != "set")
                handle(words[0].raw, argc - 1, argv + 1, false);
        } else if (parseType(sel, type)) {        // <type> [freq [gain [q]]]: the selected band
            Band b = current();
            b.type = type;
            b.freq = num(0, b.freq);
            b.gain = num(1, b.gain);
            b.q = num(2, b.q);
            modify(selected, b, output);
        } else if (sel == "type" && argc >= 1) {
            Band b = current();
            if (argv[0].a_type == A_FLOAT) b.type = static_cast<FType>(std::clamp(static_cast<int>(num(0)), 0, kNumTypes - 1));
            else if (!parseType(words[0].raw, b.type)) {
                pd_error(this, "gr.filter_ctl: unknown filter type '%s'", words[0].raw.c_str());
                return;
            }
            modify(selected, b, output);
        } else if ((sel == "freq" || sel == "gain" || sel == "q") && argc >= 1) {
            Band b = current();
            (sel == "freq" ? b.freq : sel == "gain" ? b.gain : b.q) = num(0);
            modify(selected, b, output);
        } else if (sel == "on") {
            Band b = current();
            b.on = flag(b.on);
            modify(selected, b, output);
        } else if (sel == "band" && argc >= 2) {  // band <n> <type> [freq [gain [q]]] [on|off]
            const int i = static_cast<int>(num(0, -1.0f));
            if (i < 0 || i >= bandCount()) {
                pd_error(this, "gr.filter_ctl: there is no band %d", i);
                return;
            }
            std::vector<gramsci::AtomValue> rest(words.begin() + 1, words.end());
            std::vector<Band> one;
            if (!rest[0].is_symbol) return;
            // values that are not given keep the current ones
            Band b = bands[static_cast<size_t>(i)];
            if (!parseType(rest[0].raw, b.type)) {
                pd_error(this, "gr.filter_ctl: unknown filter type '%s'", rest[0].raw.c_str());
                return;
            }
            size_t k = 1;
            float* fields[3] = {&b.freq, &b.gain, &b.q};
            for (int f = 0; f < 3 && k < rest.size() && !rest[k].is_symbol; ++f) *fields[f] = rest[k++].f;
            if (k < rest.size() && (rest[k].raw == "on" || rest[k].raw == "off")) b.on = rest[k].raw == "on";
            modify(i, b, output);
        } else if (sel == "filters") {
            std::vector<Band> parsed;
            if (!parseBands(words, parsed)) return;
            const int old = bandCount();
            bands = parsed;
            listChanged(old, output);
        } else if (sel == "bands" && argc >= 1) {
            setBandCount(static_cast<int>(num(0, 1.0f)), output);
        } else if (sel == "add") {
            std::vector<Band> parsed;
            if (words.empty()) parsed = {Band{}};
            else if (!parseBands(words, parsed)) return;
            for (const auto& b : parsed) addBand(b, output);
        } else if (sel == "remove") {
            removeBand(argc >= 1 ? static_cast<int>(num(0)) : selected, output);
        } else if (sel == "reset") {
            const int old = bandCount();
            bands = initial_bands;
            listChanged(old, output);
        } else if (sel == "select" && argc >= 1) {
            select(static_cast<int>(num(0, 0.0f)), output);
        } else if (sel == "display" || sel == "cascade") {
            if (argc < 5 || argc % 5 != 0) {
                pd_error(this, "gr.filter_ctl: %s needs 5 coefficients per biquad", sel.c_str());
                return;
            }
            external.clear();
            for (int i = 0; i + 4 < argc; i += 5)
                external.push_back({num(i), num(i + 1), num(i + 2), num(i + 3), num(i + 4)});
            display_mode = true;
            drag = Drag::None;
            redraw();
        } else if (sel == "edit") {
            display_mode = false;
            redraw();
        } else if (sel == "dump") {
            std::vector<t_atom> a;
            for (const auto& b : bands) {
                t_atom v;
                SETSYMBOL(&v, gensym(kTypeNames[static_cast<int>(b.type)])); a.push_back(v);
                SETFLOAT(&v, b.freq); a.push_back(v);
                SETFLOAT(&v, b.gain); a.push_back(v);
                SETFLOAT(&v, b.q); a.push_back(v);
                if (!b.on) { SETSYMBOL(&v, gensym("off")); a.push_back(v); }
            }
            outletAnything(OutInfo, gensym("filters"), static_cast<int>(a.size()), a.data());
        } else if (sel == "response" && argc >= 1) {
            const double f = std::clamp(static_cast<double>(num(0)), 0.0, sr * 0.5);
            std::complex<double> h{1.0, 0.0};
            if (display_mode) for (const auto& c : external) h *= responseOf(c, 2.0 * kPi * f / sr);
            else for (const auto& b : bands) h *= responseOf(design(b, sr), 2.0 * kPi * f / sr);
            t_atom a[3];
            SETFLOAT(&a[0], static_cast<t_float>(f));
            SETFLOAT(&a[1], static_cast<t_float>(20.0 * std::log10(std::max(std::abs(h), 1e-9))));
            SETFLOAT(&a[2], static_cast<t_float>(std::arg(h) * 180.0 / kPi));
            outletAnything(OutInfo, gensym("response"), 3, a);
        } else if (sel == "sr") {
            sr_override = std::max(0.0f, num(0));
            refreshSr();
            redraw();
            if (output) emitAll();
        } else if (sel == "range" && argc >= 1) { setRange(num(0, 24.0f)); redraw(); }
        else if (sel == "freqrange" && argc >= 2) { setFreqRange(num(0), num(1)); redraw(); }
        else if (sel == "logfreq") { log_freq = flag(log_freq); redraw(); }
        else if (sel == "dbscale") { db_scale = flag(db_scale); redraw(); }
        else if (sel == "phase") { phase_view = flag(phase_view); redraw(); }
        else if (sel == "header") { show_header = flag(show_header); if (!show_header && !expanded) setExpanded(true); redraw(); }
        else if (sel == "collapsed") { setExpanded(!(argc == 0 ? expanded : atom_getfloat(&argv[0]) != 0.0f)); }
        else if (sel == "expanded") { setExpanded(argc == 0 ? !expanded : atom_getfloat(&argv[0]) != 0.0f); }
        else if (sel == "bar") { show_bar = flag(show_bar); redraw(); }
        else if (sel == "label") { label = gramsci::atomsToText(argc, argv); redraw(); }
        else if ((sel == "fps" || sel == "guifps") && argc >= 1) { fps = std::clamp(num(0, 30.0f), 1.0f, 120.0f); setGuiFps(fps); }
        else if (sel == "size" && argc >= 2) { setSize(num(0), num(1)); }
        else if (sel == "dark") { dark_theme = flag(dark_theme); clearThemeName(); applyPalette(dark_theme); redraw(); }
        else if (sel == "bgcolor") color(c_bg);
        else if (sel == "curvecolor") color(c_curve);
        else if (sel == "nodecolor") color(c_node);
        else if (sel == "hlcolor") color(c_hl);
        else if (sel == "textcolor") color(c_text);
        else if (sel == "gridcolor") color(c_grid);
        else pd_error(this, "gr.filter_ctl: no method for '%s'", sel.c_str());
    }

    // ------------------------------------------------------------------ properties
    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        Atoms a;
        a.s("filters");
        for (const auto& b : bands) {
            a.s(kTypeNames[static_cast<int>(b.type)]).f(b.freq).f(b.gain).f(b.q);
            if (!b.on) a.s("off");
        }
        w.msg("set", a);
        w.msg("set", Atoms().s("select").f(static_cast<float>(selected)));
    }
    bool savesProperty(const std::string& m) const {
        return m != "set_filters" && m != "set_bands" && m != "set_select";
    }
    int bands_before_recall = 0;
    void presetBegin() { bands_before_recall = bandCount(); }
    void presetOutput() {                      // selection and coefficients, as after a new list of filters
        refreshSr();
        listChanged(bands_before_recall, true);
    }

    std::string propertyArgName(const std::string& m) const {
        if (m == "set_filters" || m == "set_select" || m == "set_flo" || m == "set_fhi") return "";
        return m.rfind("set_", 0) == 0 ? m.substr(4) : m;
    }

    void declareProperties(PropertyBuilder& b) {
        if (!b.state) declared_spec = specText();
        b.section("Filters");
        b.addText("Bands (type freq gain q)", "set_filters", declared_spec.c_str());
        b.addInt("Number of bands", "set_bands", bandCount(), 1, kMaxBands);
        b.addInt("Selected band", "set_select", selected, 0, kMaxBands - 1);
        b.addFloat("Sample rate (0 = Pure Data)", "set_sr", sr_override, 0.0f, 768000.0f);

        b.section("View");
        b.addText("Label", "set_label", label.c_str());
        b.addFloat("Range (dB)", "set_range", db_range, 3.0f, 120.0f);
        b.addFloat("Lowest frequency", "set_flo", f_lo, 0.0f, 192000.0f);
        b.addFloat("Highest frequency", "set_fhi", f_hi, 10.0f, 384000.0f);
        b.addBool("Log frequency", "set_logfreq", log_freq);
        b.addBool("Scale in dB", "set_dbscale", db_scale);
        b.addBool("Phase view", "set_phase", phase_view);
        b.addBool("Header", "set_header", show_header);
        b.addBool("Collapsed", "set_collapsed", !expanded);
        b.addBool("Control bar", "set_bar", show_bar);
        b.addFloat("GUI fps", "set_fps", fps, 1.0f, 120.0f);

        b.section("Colors");
        themeProperty(b);
        b.addBool("Dark theme", "set_dark", dark_theme);
        b.addColor("Background", "set_bgcolor", c_bg.toHex().c_str());
        b.addColor("Curve", "set_curvecolor", c_curve.toHex().c_str());
        b.addColor("Handles", "set_nodecolor", c_node.toHex().c_str());
        b.addColor("Highlight", "set_hlcolor", c_hl.toHex().c_str());
        b.addColor("Text", "set_textcolor", c_text.toHex().c_str());
        b.addColor("Grid", "set_gridcolor", c_grid.toHex().c_str());
    }

    // The 0.9.3 native panel calls this from the interface thread: the outputs go through a clock
    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || std::string(method).rfind("set_", 0) != 0) return;
        const std::string m = std::string(method).substr(4);
        gramsci::StateLock lk(stateMutex());
        if (m == "label") { label = gramsci::atomsToText(argc, argv); return; }
        if (argc < 1) return;
        const float v = atom_getfloat(&argv[0]);
        const int old = bandCount();
        bool changed = false;
        if (m == "filters") {
            const std::string text = gramsci::atomsToText(argc, argv);
            if (text == declared_spec) return;
            std::vector<gramsci::AtomValue> words;
            for (int i = 0; i < argc; ++i) words.push_back(gramsci::AtomValue::fromAtom(argv[i]));
            std::vector<Band> parsed;
            if (!parseBands(words, parsed)) return;
            bands = parsed;
            declared_spec = text;
            listChanged(old, false);
            changed = true;
        } else if (m == "bands") {
            setBandCount(static_cast<int>(v), false);
            changed = bandCount() != old;
        } else if (m == "select") select(static_cast<int>(v), false);
        else if (m == "sr") { sr_override = std::max(0.0f, v); refreshSr(); changed = true; }
        else if (m == "flo") setFreqRange(v, std::max(f_hi, v + 10.0f));
        else if (m == "fhi") setFreqRange(std::min(f_lo, std::max(0.0f, v - 10.0f)), v);
        else if (m == "dark") { dark_theme = v != 0.0f; clearThemeName(); applyPalette(dark_theme); }
        else handle(m, argc, argv, false);   // the others are the message of the same name
        if (changed) {
            pending_clear = std::max(pending_clear, old);
            clock_delay(output_clock, 0.0);
        }
    }

    static void loadbangMethod(GrFilterCtl* self, t_floatarg action) {
        if (static_cast<int>(action) == 0) self->onLoadbang();   // LB_LOAD
    }
};

extern "C" void setup_gr0x2efilter_ctl(void) {
    GrFilterCtl::registerClass("gr.filter_ctl");
    class_addmethod(GrFilterCtl::pdClass(), reinterpret_cast<t_method>(&GrFilterCtl::loadbangMethod),
                    gensym("loadbang"), A_DEFFLOAT, 0);
}
