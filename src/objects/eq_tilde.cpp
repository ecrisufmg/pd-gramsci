/**
 * @file eq_tilde.cpp
 * @brief gr.eq~ - dynamic multichannel parametric EQ & filter cascade with click-free transitions
 *
 * Up to 24 cascaded biquad bands (1 to 4 stages / 2 to 8 poles per band), supporting:
 *  - lowpass, highpass, bandpass, resonant, bandstop (notch), peak, lowshelf, highshelf, allpass
 *  - Click-free dynamic band addition, removal, bypass and parameter changes (per-sample coefficient
 *    smoothing + crossfade bypass)
 *  - Multichannel signal processing (CLASS_MULTICHANNEL)
 *  - Interactive magnitude/phase display with numbered handles, bandwidth drag, and bottom bar
 *  - Full message control and gr-preset support
 */

#include "gramsci.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kMaxBands = 24;
constexpr int kMaxOrder = 4; // up to 4 biquad stages (8 poles) per band
constexpr float kMinFreq = 10.0f;
constexpr float kMinQ = 0.05f, kMaxQ = 40.0f;
constexpr float kMaxGain = 36.0f;
constexpr float kDefaultQ = 0.707f;

enum class FType { Lowpass, Highpass, Bandpass, Resonant, Bandstop, Peak, Lowshelf, Highshelf, Allpass };
constexpr int kNumTypes = 9;
const char* const kTypeNames[kNumTypes] = {
    "lowpass", "highpass", "bandpass", "resonant", "bandstop", "peak", "lowshelf", "highshelf", "allpass"
};
const char* const kTypeShort[kNumTypes] = {"LP", "HP", "BP", "RES", "BS", "PK", "LS", "HS", "AP"};

bool parseType(const std::string& s, FType& out) {
    for (int i = 0; i < kNumTypes; ++i)
        if (s == kTypeNames[i]) { out = static_cast<FType>(i); return true; }
    if (s == "notch") { out = FType::Bandstop; return true; }
    if (s == "eq") { out = FType::Peak; return true; }
    if (s == "lp") { out = FType::Lowpass; return true; }
    if (s == "hp") { out = FType::Highpass; return true; }
    if (s == "bp") { out = FType::Bandpass; return true; }
    if (s == "res") { out = FType::Resonant; return true; }
    return false;
}

struct Band {
    FType type = FType::Peak;
    float freq = 1000.0f;
    float gain = 0.0f;
    float q = kDefaultQ;
    int order = 1; // 1..4 (2, 4, 6, 8 poles)
    bool on = true;
};

struct Coefs {
    double fb1 = 0.0, fb2 = 0.0, ff1 = 1.0, ff2 = 0.0, ff3 = 0.0;
};

Coefs design(const Band& band, double sr) {
    Coefs c;
    const double f = std::clamp(static_cast<double>(band.freq), static_cast<double>(kMinFreq), sr * 0.495);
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
            const double s = band.type == FType::Lowshelf ? 1.0 : -1.0;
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

}  // namespace

class GrEq : public gramsci::Object<GrEq> {
public:
    using Color = gramsci::Color;

    struct DspStage {
        double w1 = 0.0, w2 = 0.0;
    };

    struct DspBand {
        Coefs cur, target;
        double mix_cur = 0.0, mix_target = 0.0;
        int order = 1;
        bool active = false;
        std::vector<std::array<DspStage, kMaxOrder>> chans; // per-channel DF-II states
    };

    std::vector<Band> bands = {Band{FType::Peak, 1000.0f, 0.0f, kDefaultQ, 1, true}};
    std::vector<Band> initial_bands;
    int selected = 0;
    float glide_ms = 12.0f;
    float db_range = 24.0f;
    float out_gain_db = 0.0f;
    float dry_wet = 1.0f;
    bool phase_view = false;
    double sr = 48000.0;
    int nchans = 1;

    // DSP state guarded by dsp_mtx for lock-free/minimal-contention parameter updates
    std::mutex dsp_mtx;
    std::vector<DspBand> dsp_bands = std::vector<DspBand>(kMaxBands);
    double out_lin_cur = 1.0, out_lin_target = 1.0;
    double global_mix_cur = 1.0, global_mix_target = 1.0;
    bool dsp_dirty = true;

    // UI state
    enum class Drag { None, Handle, QOnly, EdgeLo, EdgeHi, Region, OutGain, Mix };
    Drag drag = Drag::None;
    int drag_band = -1;
    int hover_band = -1;
    float drag_edge_anchor = 1000.0f;
    float drag_start_y = 0.0f, drag_start_val = 0.0f;
    std::chrono::steady_clock::time_point last_click{};
    float last_x = -100.0f, last_y = -100.0f;

    // Theme colors
    Color c_bg, c_panel, c_grid, c_text, c_curve, c_fill, c_accent, c_dim;

    void setTheme(bool isDark) {
        dark_theme = isDark;
        c_bg     = isDark ? Color(24, 27, 34)   : Color(244, 246, 249);
        c_panel  = isDark ? Color(34, 38, 48)   : Color(228, 232, 238);
        c_grid   = isDark ? Color(255, 255, 255, 22) : Color(0, 0, 0, 22);
        c_text   = isDark ? Color(230, 234, 240) : Color(30, 34, 40);
        c_curve  = isDark ? Color(100, 195, 255) : Color(25, 110, 210);
        c_fill   = c_curve.withAlpha(0.16f);
        c_accent = isDark ? Color(235, 95, 85)   : Color(210, 60, 50);
        c_dim    = isDark ? Color(140, 148, 160) : Color(110, 118, 128);
    }

    bool dark_theme = true;

    void onTheme(const gramsci::theme::Theme& t) {
        dark_theme = t.dark();
        c_bg     = t.well;
        c_panel  = t.surface;
        c_grid   = t.border.withAlpha(0.35f);
        c_text   = t.text;
        c_curve  = t.accent;
        c_fill   = t.accent.withAlpha(0.16f);
        c_accent = t.button;
        c_dim    = t.textDim;
    }

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
        glide_ms = std::max(0.0f, p.getFloat("glide g", 12.0f));
        db_range = std::clamp(p.getFloat("range r", 24.0f), 6.0f, kMaxGain);
        out_gain_db = std::clamp(p.getFloat("outgain master", 0.0f), -60.0f, 24.0f);
        dry_wet = std::clamp(p.getFloat("mix drywet", 1.0f), 0.0f, 1.0f);
        phase_view = p.getString("view", "mag") == "phase";

        const auto& pos = p.positional();
        if (!pos.empty()) {
            std::vector<Band> parsed;
            if (parseBands(pos, parsed) && !parsed.empty()) bands = parsed;
        }
        if (p.has("filters")) {
            std::vector<Band> parsed;
            if (parseBands(p.getValues("filters"), parsed) && !parsed.empty()) bands = parsed;
        }
        initial_bands = bands;

        setTheme(p.getBool("dark", true));
        useTheme(p);
        setResizable(true, 220, 120, false);
        setSize(p.getFloat("width w", 400.0f), p.getFloat("height h", 180.0f));

        createDspOutlets(1, 1);
        syncDsp(true);
    }

    static bool parseBands(const std::vector<gramsci::AtomValue>& toks, std::vector<Band>& out) {
        out.clear();
        size_t i = 0;
        while (i < toks.size() && static_cast<int>(out.size()) < kMaxBands) {
            FType t;
            if (!toks[i].is_symbol || !parseType(toks[i].raw, t)) return false;
            ++i;
            Band b;
            b.type = t;
            if (i < toks.size() && !toks[i].is_symbol) b.freq = std::clamp(toks[i++].f, kMinFreq, 22000.0f);
            if (i < toks.size() && !toks[i].is_symbol) b.gain = std::clamp(toks[i++].f, -kMaxGain, kMaxGain);
            if (i < toks.size() && !toks[i].is_symbol) b.q = std::clamp(toks[i++].f, kMinQ, kMaxQ);
            if (i < toks.size() && !toks[i].is_symbol) b.order = std::clamp(static_cast<int>(toks[i++].f), 1, kMaxOrder);
            if (i < toks.size() && toks[i].is_symbol && (toks[i].raw == "on" || toks[i].raw == "off")) {
                b.on = (toks[i++].raw == "on");
            }
            out.push_back(b);
        }
        return !out.empty();
    }

    void syncDsp(bool snap = false) {
        std::lock_guard<std::mutex> lk(dsp_mtx);
        out_lin_target = std::pow(10.0, static_cast<double>(out_gain_db) / 20.0);
        global_mix_target = std::clamp(static_cast<double>(dry_wet), 0.0, 1.0);
        if (snap) {
            out_lin_cur = out_lin_target;
            global_mix_cur = global_mix_target;
        }
        for (int i = 0; i < kMaxBands; ++i) {
            DspBand& db = dsp_bands[static_cast<size_t>(i)];
            if (static_cast<int>(db.chans.size()) < nchans) db.chans.resize(static_cast<size_t>(nchans));
            if (i < static_cast<int>(bands.size())) {
                const Band& b = bands[static_cast<size_t>(i)];
                db.target = design(b, sr);
                db.order = std::clamp(b.order, 1, kMaxOrder);
                db.mix_target = b.on ? 1.0 : 0.0;
                if (snap) {
                    db.cur = db.target;
                    db.mix_cur = db.mix_target;
                } else if (!db.active && db.mix_target > 0.0) {
                    // Freshly added/enabled band: reset filter memory before fading in
                    for (auto& ch : db.chans)
                        for (auto& st : ch) st = DspStage{};
                    db.cur = db.target;
                }
                db.active = true;
            } else {
                db.mix_target = 0.0;
                if (snap) {
                    db.mix_cur = 0.0;
                    db.active = false;
                }
            }
        }
    }

    // ------------------------------------------------------------------ DSP
    void dspSetup(t_signal** sp) {
        sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
        nchans = std::max(1, static_cast<int>(sp[0]->s_nchans));
        signal_setmultiout(&sp[1], nchans);
        syncDsp(true);
        dspAdd(sp[0]->s_vec, sp[1]->s_vec, static_cast<int>(sp[0]->s_n));
    }

    void perform(t_sample* const* /*in*/, t_sample* const* /*out*/, int /*n*/) {}

    // Override direct vector perform via dspAdd overload? Use standard Object::dspSetup pattern:
    // Let's check: Object::dspAdd(t_sample* in, t_sample* out, int n) calls perform(in, out, n)!
    void dspAdd(t_sample* in, t_sample* out, int n) {
        dsp_add(performCB, 4, this, in, out, static_cast<t_int>(n));
    }

    static t_int* performCB(t_int* w) {
        auto* self = reinterpret_cast<GrEq*>(w[1]);
        const auto* in = reinterpret_cast<const t_sample*>(w[2]);
        auto* out = reinterpret_cast<t_sample*>(w[3]);
        const int n = static_cast<int>(w[4]);
        self->processBlock(in, out, n);
        return w + 5;
    }

    void processBlock(const t_sample* in, t_sample* out, int n) {
        std::unique_lock<std::mutex> lk(dsp_mtx, std::try_to_lock);
        const int total = n * nchans;
        for (int i = 0; i < total; ++i) out[i] = in[i];
        if (!lk.owns_lock()) return;

        const double alpha = glide_ms > 0.05f
            ? (1.0 - std::exp(-1.0 / (sr * static_cast<double>(glide_ms) * 0.001)))
            : 1.0;

        for (auto& db : dsp_bands) {
            if (!db.active && db.mix_cur <= 1e-7) continue;
            const int ord = db.order;
            for (int s = 0; s < n; ++s) {
                db.cur.fb1 += alpha * (db.target.fb1 - db.cur.fb1);
                db.cur.fb2 += alpha * (db.target.fb2 - db.cur.fb2);
                db.cur.ff1 += alpha * (db.target.ff1 - db.cur.ff1);
                db.cur.ff2 += alpha * (db.target.ff2 - db.cur.ff2);
                db.cur.ff3 += alpha * (db.target.ff3 - db.cur.ff3);
                db.mix_cur += alpha * (db.mix_target - db.mix_cur);

                const double mix = db.mix_cur;
                if (mix <= 1e-7) continue;

                for (int ch = 0; ch < nchans; ++ch) {
                    const int idx = ch * n + s;
                    const double dry = static_cast<double>(out[idx]);
                    double y = dry;
                    auto& stages = db.chans[static_cast<size_t>(ch)];
                    for (int st = 0; st < ord; ++st) {
                        double& w1 = stages[static_cast<size_t>(st)].w1;
                        double& w2 = stages[static_cast<size_t>(st)].w2;
                        const double w = y + db.cur.fb1 * w1 + db.cur.fb2 * w2;
                        y = db.cur.ff1 * w + db.cur.ff2 * w1 + db.cur.ff3 * w2;
                        w2 = w1;
                        w1 = w;
                    }
                    out[idx] = static_cast<t_sample>(dry + mix * (y - dry));
                }
            }
            if (db.mix_target == 0.0 && db.mix_cur <= 1e-6) {
                db.mix_cur = 0.0;
                db.active = false;
            }
        }

        // Global dry/wet mix and output gain (smoothed per sample)
        for (int s = 0; s < n; ++s) {
            out_lin_cur += alpha * (out_lin_target - out_lin_cur);
            global_mix_cur += alpha * (global_mix_target - global_mix_cur);
            const double gm = global_mix_cur;
            const double og = out_lin_cur;
            for (int ch = 0; ch < nchans; ++ch) {
                const int idx = ch * n + s;
                const double dry = static_cast<double>(in[idx]);
                const double wet = static_cast<double>(out[idx]);
                out[idx] = static_cast<t_sample>((dry + gm * (wet - dry)) * og);
            }
        }
    }

    // ------------------------------------------------------------------ geometry & plot
    static constexpr float kBarH = 22.0f;
    static constexpr float kPadL = 28.0f, kPadR = 10.0f, kPadT = 8.0f, kPadB = 16.0f;

    void plotRect(float& px, float& py, float& pw, float& ph) const {
        px = kPadL;
        py = kPadT;
        pw = std::max(40.0f, static_cast<float>(width()) - kPadL - kPadR);
        ph = std::max(30.0f, static_cast<float>(height()) - kBarH - kPadT - kPadB);
    }

    float freqToX(float f, float px, float pw) const {
        const float lo = std::log10(20.0f), hi = std::log10(20000.0f);
        const float u = (std::log10(std::clamp(f, 20.0f, 20000.0f)) - lo) / (hi - lo);
        return px + u * pw;
    }

    float xToFreq(float x, float px, float pw) const {
        const float lo = std::log10(20.0f), hi = std::log10(20000.0f);
        const float u = std::clamp((x - px) / pw, 0.0f, 1.0f);
        return std::pow(10.0f, lo + u * (hi - lo));
    }

    float gainToY(float db, float py, float ph) const {
        const float u = 0.5f - db / (2.0f * db_range);
        return py + std::clamp(u, 0.0f, 1.0f) * ph;
    }

    float yToGain(float y, float py, float ph) const {
        const float u = std::clamp((y - py) / ph, 0.0f, 1.0f);
        return (0.5f - u) * 2.0f * db_range;
    }

    static bool hasGain(FType t) {
        return t == FType::Peak || t == FType::Lowshelf || t == FType::Highshelf;
    }

    void bandHandlePos(int i, float px, float py, float pw, float ph, float& hx, float& hy) const {
        const Band& b = bands[static_cast<size_t>(i)];
        hx = freqToX(b.freq, px, pw);
        if (hasGain(b.type)) {
            hy = gainToY(b.gain, py, ph);
        } else {
            const float u = std::clamp((std::log10(b.q) - std::log10(kMinQ)) / (std::log10(kMaxQ) - std::log10(kMinQ)), 0.0f, 1.0f);
            hy = py + (1.0f - u) * ph;
        }
    }

    static Color typeColor(FType t) {
        switch (t) {
            case FType::Lowpass:   return Color(96, 165, 250);
            case FType::Highpass:  return Color(167, 139, 250);
            case FType::Bandpass:  return Color(52, 211, 153);
            case FType::Resonant:  return Color(251, 191, 36);
            case FType::Bandstop:  return Color(248, 113, 113);
            case FType::Peak:      return Color(56, 189, 248);
            case FType::Lowshelf:  return Color(129, 140, 248);
            case FType::Highshelf: return Color(244, 114, 182);
            case FType::Allpass:   return Color(148, 163, 184);
        }
        return Color(100, 195, 255);
    }

    static void bandEdges(const Band& b, float& f_lo, float& f_hi) {
        const float q = std::clamp(b.q, kMinQ, kMaxQ);
        const float half = 0.5f / q;
        const float root = std::sqrt(1.0f + half * half);
        f_lo = std::max(kMinFreq, b.freq * (root - half));
        f_hi = std::min(22000.0f, b.freq * (root + half));
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 5.0f);

        float px, py, pw, ph;
        plotRect(px, py, pw, ph);

        // Grid: frequencies
        g.setColor(c_grid);
        for (float f : {20.0f, 50.0f, 100.0f, 200.0f, 500.0f, 1000.0f, 2000.0f, 5000.0f, 10000.0f, 20000.0f}) {
            const float x = freqToX(f, px, pw);
            g.drawLine(x, py, x, py + ph, 1.0f);
        }
        // Grid: 0 dB & +/- half range
        for (float db : {-db_range * 0.5f, 0.0f, db_range * 0.5f}) {
            const float y = gainToY(db, py, ph);
            g.setColor(db == 0.0f ? c_grid.withAlpha(0.55f) : c_grid);
            g.drawLine(px, y, px + pw, y, 1.0f);
        }

        // Selected band bandwidth region (gr.play~ style selection with draggable edges)
        if (!bands.empty()) {
            const Band& sb = bands[static_cast<size_t>(std::clamp(selected, 0, static_cast<int>(bands.size()) - 1))];
            float f_lo = sb.freq, f_hi = sb.freq;
            bandEdges(sb, f_lo, f_hi);
            const float x_lo = freqToX(f_lo, px, pw);
            const float x_hi = freqToX(f_hi, px, pw);
            const Color bc = typeColor(sb.type);
            g.setColor(bc.withAlpha(0.11f));
            g.fillRect(x_lo, py, std::max(2.0f, x_hi - x_lo), ph);
            g.setColor(bc.withAlpha(0.55f));
            g.drawLine(x_lo, py, x_lo, py + ph, 1.4f);
            g.drawLine(x_hi, py, x_hi, py + ph, 1.4f);
        }

        // Combined frequency response curve
        const int steps = std::max(64, static_cast<int>(pw * 0.5f));
        std::vector<Coefs> coefs(bands.size());
        for (size_t i = 0; i < bands.size(); ++i) coefs[i] = design(bands[i], sr);

        gramsci::Path curve, area;
        const float y0 = gainToY(0.0f, py, ph);
        for (int s = 0; s <= steps; ++s) {
            const float u = static_cast<float>(s) / static_cast<float>(steps);
            const float x = px + u * pw;
            const double f = xToFreq(x, px, pw);
            const double w = 2.0 * kPi * f / sr;
            std::complex<double> total(1.0, 0.0);
            for (size_t i = 0; i < bands.size(); ++i) {
                if (!bands[i].on) continue;
                const auto resp = responseOf(coefs[i], w);
                for (int ord = 0; ord < bands[i].order; ++ord) total *= resp;
            }
            float y = y0;
            if (phase_view) {
                const double phs = std::arg(total) / kPi;
                y = py + static_cast<float>(0.5 - 0.5 * phs) * ph;
            } else {
                const double mag = std::max(1e-6, std::abs(total));
                const float db = static_cast<float>(20.0 * std::log10(mag));
                y = gainToY(db, py, ph);
            }
            if (s == 0) {
                curve.moveTo(x, y);
                area.moveTo(x, y0);
                area.lineTo(x, y);
            } else {
                curve.lineTo(x, y);
                area.lineTo(x, y);
            }
        }
        area.lineTo(px + pw, y0);
        area.lineTo(px, y0);

        if (!phase_view) {
            g.setColor(c_fill);
            g.fillPath(area);
        }
        g.setColor(c_curve);
        g.strokePath(curve, 1.8f);

        // Axis labels
        g.setColor(c_dim);
        for (float f : {50.0f, 100.0f, 500.0f, 1000.0f, 5000.0f, 10000.0f}) {
            const float x = freqToX(f, px, pw);
            const std::string lbl = formatFreq(f);
            const float tw = textWidth(lbl, 7.5f);
            drawTextCY(g, lbl, x - tw * 0.5f, py + ph + 8.0f, tw + 4.0f, 7.5f);
        }
        drawTextCY(g, "0dB", 2.0f, y0, kPadL - 4.0f, 7.5f);

        // Band handles (colored by filter type)
        for (int i = 0; i < static_cast<int>(bands.size()); ++i) {
            float hx, hy;
            bandHandlePos(i, px, py, pw, ph, hx, hy);
            const bool sel = (i == selected);
            const bool on = bands[static_cast<size_t>(i)].on;
            const float r = sel ? 8.0f : 6.5f;
            const Color tc = typeColor(bands[static_cast<size_t>(i)].type);
            g.setColor(on ? tc : c_dim.withAlpha(0.45f));
            g.fillEllipse(hx - r, hy - r, r * 2.0f, r * 2.0f);
            g.setColor(sel ? Color(255, 255, 255) : c_bg);
            g.strokeEllipse(hx - r, hy - r, r * 2.0f, r * 2.0f, sel ? 1.8f : 1.2f);
            g.setColor(Color(20, 24, 30));
            const std::string num_str = std::to_string(i + 1);
            const float nw = textWidth(num_str, 7.5f);
            drawTextCY(g, num_str, hx - nw * 0.5f, hy, nw + 2.0f, 7.5f);
        }

        // Bottom control bar with distinct color per field + global Mix & OutGain + '+' / '-'
        const float by = H - kBarH;
        g.setColor(c_panel);
        g.fillRoundedRect(1.0f, by, W - 2.0f, kBarH - 1.0f, 4.0f);
        const float cy = by + kBarH * 0.5f;
        const float fs = 8.3f;
        if (!bands.empty()) {
            const Band& b = bands[static_cast<size_t>(std::clamp(selected, 0, static_cast<int>(bands.size()) - 1))];
            char buf_t[24], buf_f[24], buf_q[24], buf_g[24], buf_p[24];
            std::snprintf(buf_t, sizeof buf_t, "#%d %s", selected + 1, kTypeShort[static_cast<int>(b.type)]);
            std::snprintf(buf_f, sizeof buf_f, "%sHz", formatFreq(b.freq).c_str());
            std::snprintf(buf_q, sizeof buf_q, "Q%.2f", b.q);
            std::snprintf(buf_g, sizeof buf_g, "%+.1fdB", b.gain);
            std::snprintf(buf_p, sizeof buf_p, "%dp %s", b.order * 2, b.on ? "on" : "off");

            const Color c_freq = dark_theme ? Color(105, 190, 255) : Color(20, 105, 200);
            const Color c_q    = dark_theme ? Color(250, 185, 75)  : Color(190, 110, 10);
            const Color c_gain = b.gain >= 0.0f
                ? (dark_theme ? Color(95, 220, 145) : Color(20, 140, 70))
                : (dark_theme ? Color(248, 125, 125) : Color(195, 50, 50));

            float tx = 8.0f;
            auto putField = [&](const char* txt, Color col) {
                const float tw = textWidth(txt, fs) + 4.0f;
                if (tx + tw > W - 155.0f) return;
                g.setColor(col);
                drawTextCY(g, txt, tx, cy, tw, fs);
                tx += tw + 5.0f;
            };
            putField(buf_t, typeColor(b.type));
            putField(buf_f, c_freq);
            putField(buf_q, c_q);
            putField(buf_g, c_gain);
            putField(buf_p, b.on ? c_text : c_dim);
        }

        // Right side of bar: Mix, Out, '+', '-'
        char buf_mix[24], buf_out[24];
        std::snprintf(buf_mix, sizeof buf_mix, "Mix %.0f%%", dry_wet * 100.0f);
        std::snprintf(buf_out, sizeof buf_out, "Out %+.1f", out_gain_db);
        const float w_mix = textWidth(buf_mix, fs) + 4.0f;
        const float w_out = textWidth(buf_out, fs) + 4.0f;
        g.setColor(dark_theme ? Color(185, 155, 255) : Color(110, 65, 195));
        drawTextCY(g, buf_mix, W - 44.0f - w_out - w_mix - 6.0f, cy, w_mix, fs);
        g.setColor(c_text);
        drawTextCY(g, buf_out, W - 44.0f - w_out, cy, w_out, fs);

        g.setColor(c_text.withAlpha(0.85f));
        drawTextCY(g, "+", W - 36.0f, cy, 14.0f, 10.0f);
        drawTextCY(g, "-", W - 18.0f, cy, 14.0f, 10.0f);
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const bool shift = (mods & 1) != 0;
        const bool alt = (mods & (isPlugDataBackend() ? 4 : 2)) != 0;

        const auto now = std::chrono::steady_clock::now();
        const bool dbl = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click).count() < 350 &&
                         std::abs(x - last_x) < 5.0f && std::abs(y - last_y) < 5.0f;
        last_click = dbl ? std::chrono::steady_clock::time_point{} : now;
        last_x = x;
        last_y = y;

        // Bottom bar clicks / drags
        if (y >= H - kBarH) {
            const float fs = 8.3f;
            char buf_mix[24], buf_out[24];
            std::snprintf(buf_mix, sizeof buf_mix, "Mix %.0f%%", dry_wet * 100.0f);
            std::snprintf(buf_out, sizeof buf_out, "Out %+.1f", out_gain_db);
            const float w_mix = textWidth(buf_mix, fs) + 4.0f;
            const float w_out = textWidth(buf_out, fs) + 4.0f;
            const float x_out = W - 44.0f - w_out;
            const float x_mix = x_out - w_mix - 6.0f;

            if (x >= W - 42.0f && x < W - 22.0f) {
                addBand(Band{FType::Peak, 1000.0f, 0.0f, kDefaultQ, 1, true});
            } else if (x >= W - 22.0f) {
                removeBand(selected);
            } else if (x >= x_out && x < W - 44.0f) {
                if (dbl) {
                    out_gain_db = 0.0f;
                    syncDsp();
                    repaint(gramsci::LAYER_MAIN);
                } else {
                    drag = Drag::OutGain;
                    drag_start_y = y;
                    drag_start_val = out_gain_db;
                }
            } else if (x >= x_mix && x < x_out) {
                if (dbl) {
                    dry_wet = 1.0f;
                    syncDsp();
                    repaint(gramsci::LAYER_MAIN);
                } else {
                    drag = Drag::Mix;
                    drag_start_y = y;
                    drag_start_val = dry_wet;
                }
            } else if (!bands.empty()) {
                Band& b = bands[static_cast<size_t>(selected)];
                if (x < 56.0f) {
                    b.type = static_cast<FType>((static_cast<int>(b.type) + 1) % kNumTypes);
                } else if (x >= 56.0f && x < 110.0f) {
                    selected = (selected + 1) % static_cast<int>(bands.size());
                } else if (x >= 110.0f && x < 170.0f) {
                    b.order = (b.order % kMaxOrder) + 1;
                } else {
                    b.on = !b.on;
                }
                syncDsp();
                emitInfo();
                repaint(gramsci::LAYER_MAIN);
            }
            return;
        }

        float px, py, pw, ph;
        plotRect(px, py, pw, ph);
        int hit = -1;
        float best_d = 14.0f;
        for (int i = 0; i < static_cast<int>(bands.size()); ++i) {
            float hx, hy;
            bandHandlePos(i, px, py, pw, ph, hx, hy);
            const float d = std::hypot(x - hx, y - hy);
            if (d < best_d) { best_d = d; hit = i; }
        }

        if (hit >= 0) {
            selected = hit;
            if (alt && bands.size() > 1) {
                removeBand(hit);
                return;
            }
            if (dbl) {
                bands[static_cast<size_t>(hit)].on = !bands[static_cast<size_t>(hit)].on;
                syncDsp();
                emitInfo();
                repaint(gramsci::LAYER_MAIN);
                return;
            }
            drag = shift ? Drag::QOnly : Drag::Handle;
            drag_band = hit;
            repaint(gramsci::LAYER_MAIN);
            return;
        }

        // Bandwidth region edge/body drag (gr.play~ style)
        if (!bands.empty() && !dbl) {
            const Band& sb = bands[static_cast<size_t>(selected)];
            float f_lo = sb.freq, f_hi = sb.freq;
            bandEdges(sb, f_lo, f_hi);
            const float x_lo = freqToX(f_lo, px, pw);
            const float x_hi = freqToX(f_hi, px, pw);
            if (std::abs(x - x_lo) <= 7.0f) {
                drag = Drag::EdgeLo;
                drag_band = selected;
                drag_edge_anchor = f_hi;
                return;
            }
            if (std::abs(x - x_hi) <= 7.0f) {
                drag = Drag::EdgeHi;
                drag_band = selected;
                drag_edge_anchor = f_lo;
                return;
            }
            if (x > x_lo && x < x_hi) {
                drag = Drag::Region;
                drag_band = selected;
                return;
            }
        }

        if (dbl && static_cast<int>(bands.size()) < kMaxBands) {
            Band b;
            b.type = FType::Peak;
            b.freq = xToFreq(x, px, pw);
            b.gain = yToGain(y, py, ph);
            addBand(b);
        }
    }

    void mouseDragged(float x, float y, float, float dy, int) {
        if (drag == Drag::OutGain) {
            out_gain_db = std::clamp(drag_start_val + (drag_start_y - y) * 0.25f, -60.0f, 24.0f);
            syncDsp();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (drag == Drag::Mix) {
            dry_wet = std::clamp(drag_start_val + (drag_start_y - y) * 0.01f, 0.0f, 1.0f);
            syncDsp();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (drag == Drag::None || drag_band < 0 || drag_band >= static_cast<int>(bands.size())) return;
        float px, py, pw, ph;
        plotRect(px, py, pw, ph);
        Band& b = bands[static_cast<size_t>(drag_band)];
        if (drag == Drag::QOnly) {
            b.q = std::clamp(b.q * std::pow(2.0f, -dy * 0.02f), kMinQ, kMaxQ);
        } else if (drag == Drag::EdgeLo) {
            const float f_hi = std::max(20.0f, drag_edge_anchor);
            const float f_lo = std::clamp(xToFreq(x, px, pw), kMinFreq, f_hi * 0.98f);
            b.freq = std::sqrt(f_lo * f_hi);
            b.q = std::clamp(b.freq / std::max(1.0f, f_hi - f_lo), kMinQ, kMaxQ);
        } else if (drag == Drag::EdgeHi) {
            const float f_lo = std::max(kMinFreq, drag_edge_anchor);
            const float f_hi = std::clamp(xToFreq(x, px, pw), f_lo * 1.02f, 22000.0f);
            b.freq = std::sqrt(f_lo * f_hi);
            b.q = std::clamp(b.freq / std::max(1.0f, f_hi - f_lo), kMinQ, kMaxQ);
        } else if (drag == Drag::Region) {
            b.freq = xToFreq(x, px, pw);
        } else {
            b.freq = xToFreq(x, px, pw);
            if (hasGain(b.type)) {
                b.gain = std::clamp(yToGain(y, py, ph), -kMaxGain, kMaxGain);
            } else {
                const float u = 1.0f - std::clamp((y - py) / ph, 0.0f, 1.0f);
                b.q = std::pow(10.0f, std::log10(kMinQ) + u * (std::log10(kMaxQ) - std::log10(kMinQ)));
            }
        }
        syncDsp();
        emitInfo();
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseReleased(float, float, int) { drag = Drag::None; drag_band = -1; }

    // ------------------------------------------------------------------ messages & presets
    void addBand(const Band& b) {
        if (static_cast<int>(bands.size()) >= kMaxBands) return;
        bands.push_back(b);
        selected = static_cast<int>(bands.size()) - 1;
        syncDsp();
        emitInfo();
        repaint(gramsci::LAYER_MAIN);
    }

    void removeBand(int idx) {
        if (bands.size() <= 1 || idx < 0 || idx >= static_cast<int>(bands.size())) return;
        bands.erase(bands.begin() + idx);
        selected = std::clamp(selected, 0, static_cast<int>(bands.size()) - 1);
        syncDsp();
        emitInfo();
        repaint(gramsci::LAYER_MAIN);
    }

    void emitInfo() {
        if (bands.empty()) return;
        const Band& b = bands[static_cast<size_t>(std::clamp(selected, 0, static_cast<int>(bands.size()) - 1))];
        Atoms a;
        a.f(static_cast<float>(selected))
         .s(kTypeNames[static_cast<int>(b.type)])
         .f(b.freq)
         .f(b.gain)
         .f(b.q)
         .f(static_cast<float>(b.order * 2))
         .f(b.on ? 1.0f : 0.0f);
        outletAnything(1, gensym("band"), static_cast<int>(a.v.size()), a.v.data());
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;
        std::vector<gramsci::AtomValue> words;
        for (int i = 0; i < argc; ++i) words.push_back(gramsci::AtomValue::fromAtom(argv[i]));
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };

        FType ft;
        if (parseType(sel, ft)) {
            Band& b = bands[static_cast<size_t>(selected)];
            b.type = ft;
            b.freq = std::clamp(num(0, b.freq), kMinFreq, 22000.0f);
            b.gain = std::clamp(num(1, b.gain), -kMaxGain, kMaxGain);
            b.q = std::clamp(num(2, b.q), kMinQ, kMaxQ);
            b.order = std::clamp(static_cast<int>(num(3, static_cast<float>(b.order))), 1, kMaxOrder);
        } else if (sel == "type" && argc >= 1) {
            Band& b = bands[static_cast<size_t>(selected)];
            if (argv[0].a_type == A_FLOAT) b.type = static_cast<FType>(std::clamp(static_cast<int>(num(0)), 0, kNumTypes - 1));
            else if (!parseType(words[0].raw, b.type)) {
                pd_error(this, "gr.eq~: unknown filter type '%s'", words[0].raw.c_str());
                return;
            }
        } else if (sel == "freq" && argc >= 1) {
            bands[static_cast<size_t>(selected)].freq = std::clamp(num(0), kMinFreq, 22000.0f);
        } else if (sel == "gain" && argc >= 1) {
            bands[static_cast<size_t>(selected)].gain = std::clamp(num(0), -kMaxGain, kMaxGain);
        } else if (sel == "q" && argc >= 1) {
            bands[static_cast<size_t>(selected)].q = std::clamp(num(0), kMinQ, kMaxQ);
        } else if (sel == "order" && argc >= 1) {
            bands[static_cast<size_t>(selected)].order = std::clamp(static_cast<int>(num(0)), 1, kMaxOrder);
        } else if (sel == "poles" && argc >= 1) {
            bands[static_cast<size_t>(selected)].order = std::clamp(static_cast<int>(std::round(num(0) * 0.5f)), 1, kMaxOrder);
        } else if (sel == "on") {
            bands[static_cast<size_t>(selected)].on = (argc == 0) ? !bands[static_cast<size_t>(selected)].on : (num(0) != 0.0f);
        } else if (sel == "bypass") {
            bands[static_cast<size_t>(selected)].on = (argc == 0) ? false : (num(0) == 0.0f);
        } else if (sel == "select" && argc >= 1) {
            selected = std::clamp(static_cast<int>(num(0)), 0, static_cast<int>(bands.size()) - 1);
        } else if (sel == "add") {
            if (words.empty()) {
                addBand(Band{});
                return;
            }
            std::vector<Band> parsed;
            if (parseBands(words, parsed)) {
                for (const auto& b : parsed) addBand(b);
            }
            return;
        } else if (sel == "remove") {
            removeBand(argc >= 1 ? static_cast<int>(num(0)) : selected);
            return;
        } else if (sel == "clear") {
            bands = {Band{FType::Peak, 1000.0f, 0.0f, kDefaultQ, 1, false}};
            selected = 0;
        } else if (sel == "reset") {
            bands = initial_bands;
            selected = 0;
        } else if (sel == "band" && argc >= 2) {
            const int idx = static_cast<int>(num(0, -1.0f));
            if (idx < 0 || idx >= static_cast<int>(bands.size())) return;
            std::vector<gramsci::AtomValue> rest(words.begin() + 1, words.end());
            std::vector<Band> parsed;
            if (parseBands(rest, parsed) && !parsed.empty()) bands[static_cast<size_t>(idx)] = parsed[0];
        } else if (sel == "filters") {
            std::vector<Band> parsed;
            if (parseBands(words, parsed)) {
                bands = parsed;
                selected = std::clamp(selected, 0, static_cast<int>(bands.size()) - 1);
            }
        } else if (sel == "glide" && argc >= 1) {
            glide_ms = std::max(0.0f, num(0));
            return;
        } else if ((sel == "outgain" || sel == "master") && argc >= 1) {
            out_gain_db = std::clamp(num(0), -60.0f, 24.0f);
        } else if ((sel == "mix" || sel == "drywet") && argc >= 1) {
            dry_wet = std::clamp(num(0), 0.0f, 1.0f);
        } else if (sel == "range" && argc >= 1) {
            db_range = std::clamp(num(0), 6.0f, kMaxGain);
        } else if (sel == "view" && argc >= 1) {
            phase_view = words[0].raw == "phase";
        } else if (sel == "info") {
            emitInfo();
            return;
        } else {
            pd_error(this, "gr.eq~: unknown message '%s'", sel.c_str());
            return;
        }
        syncDsp();
        emitInfo();
        repaint(gramsci::LAYER_MAIN);
    }

    void saveState(StateWriter& w) {
        Atoms args;
        for (const auto& b : bands) {
            args.s(kTypeNames[static_cast<int>(b.type)])
                .f(b.freq)
                .f(b.gain)
                .f(b.q)
                .f(static_cast<float>(b.order))
                .s(b.on ? "on" : "off");
        }
        w.msg("filters", args);
        w.msg("outgain", {out_gain_db});
        w.msg("mix", {dry_wet});
    }

    void presetOutput() { emitInfo(); }

    void declareProperties(PropertyBuilder& b) {
        b.section("EQ");
        b.addFloat("Output gain (dB)", "outgain", out_gain_db, -60.0f, 24.0f);
        b.addFloat("Dry/Wet mix", "mix", dry_wet, 0.0f, 1.0f);
        b.addFloat("Glide (ms)", "glide", glide_ms, 0.0f, 500.0f);
        b.addFloat("Display dB range", "range", db_range, 6.0f, kMaxGain);
        b.addCombo("View", "view", phase_view ? 1 : 0, {"mag", "phase"});
        b.section("Appearance");
        themeProperty(b);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        onAnything(0, gensym(method), argc, argv);
    }
};

extern "C" void setup_gr0x2eeq_tilde(void) {
    GrEq::registerClass("gr.eq~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    GrEq::registerAlias("gr.filter~");
}

extern "C" void setup_gr0x2eeq0x7e(void) { setup_gr0x2eeq_tilde(); }
