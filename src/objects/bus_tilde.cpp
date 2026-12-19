/**
 * @file bus_tilde.cpp
 * @brief gr.bus~ (aliases gr.mco~ and gr.mci~) - unified multichannel router and mixer
 *
 * One source file compiled under three names:
 *   gr.bus~   (GR_BUS_KIND=0, default @side in, configurable @side in|out)
 *   gr.mco~  (GR_BUS_KIND=1, default @side in: selects channels from a multichannel input to outputs)
 *   gr.mci~  (GR_BUS_KIND=2, default @side out: places input channels into selected channels of a bus)
 *
 * Channels count from 0. Two sides (@side):
 *   in   selects "count" channels from the input starting at "first" (or "all 1"), then routes them
 *        "direct" (1-to-1) or "mix" into "outs" channels (or @split 1 separate outlets).
 *   out  places the input channels into "count" channels of an "outs"-channel bus starting at "first"
 *        (or "all 1"), "direct" (1-to-1) or "mix".
 *
 * Input: one multichannel signal, or @ins N separate signal inlets concatenated sequentially.
 * Per-strip gain, mute and solo: gain <ch> <x>, chgain <ch> <x>, chgaindb <ch> <dB>, mute <ch> <0|1>,
 * chmute <ch> <0|1>, solo <ch> <0|1>, solo clear, reset. Shift+click toggles strip mute, Alt+click
 * toggles strip solo, Shift+drag vertically adjusts strip gain.
 */

#include "gramsci.hpp"

#include <cstring>

#ifndef GR_BUS_KIND
#define GR_BUS_KIND 0
#endif

enum { kBus = 0, kMco = 1, kMci = 2 };

template <int Kind>
class GrBus : public gramsci::Object<GrBus<Kind>> {
public:
    using Base = gramsci::Object<GrBus<Kind>>;
    using Base::hdr;
    using Base::repaint;
    using Base::stateMutex;
    using Base::width;
    using Base::height;
    using Base::setSize;
    using Base::setResizable;
    using Base::createDspOutlets;
    using Base::outletAnything;
    using Base::restoringState;
    using Base::useTheme;
    using Base::themeProperty;
    using Base::clearThemeName;
    using Base::guiFps;
    using Base::setGuiFps;
    using Base::stopRenderWorker;
    using Base::textWidth;
    using Base::drawTextCY;
    using Base::drawObjectName;
    using PropertyBuilder = typename Base::PropertyBuilder;
    using StateWriter = typename Base::StateWriter;
    using Atoms = typename Base::Atoms;

    static constexpr int kMaxChan = 512;
    static constexpr int kMaxOut = 128;               // limit for split / mix outputs
    static constexpr int kMaxInlets = 64;             // separate signal inlets with @ins
    static constexpr int kCols = 600;                 // envelope columns kept per channel
    static constexpr float kCompactH = 34.0f;    // title + controls
    static constexpr float kHeaderH = kCompactH;
    static constexpr float kTitleH = 17.0f;     // strip with the object name, as in gr.dac~
    static constexpr float kMinExpanded = 61.0f;
    static constexpr float kMinWidth = 240.0f;
    static constexpr float kFloorDb = -60.0f;
    static constexpr float kFallDbs = 30.0f;
    static constexpr int kMixed = -2;
    enum View { Numbers = 0, Vu = 1, Wave = 2 };
    enum Side { SideIn = 0, SideOut = 1 };

    static constexpr const char* kName = Kind == kMco ? "gr.mco~" : Kind == kMci ? "gr.mci~" : "gr.bus~";

    // routing (changed on Pd's thread, which also runs the DSP)
    int side = Kind == kMci ? SideOut : SideIn;
    int first = 0;
    int count = 2;
    bool all = false;
    bool mix = false;
    int outs = Kind == kMci ? 8 : 2;   // SideIn: mix output count; SideOut: bus width
    int step = 0;                      // 0 = selection size
    bool wrap = true;
    int norm = 0;                      // 0 power, 1 average, 2 none
    float gain = 1.0f;
    bool mute = false;
    float ramp_ms = 10.0f;
    bool split = false;                // creation only: separate signal outlets
    int ins = 0;                       // creation only: separate signal inlets (0 = 1 multichannel inlet)

    // per-strip gain, mute, solo (indexed by input channel in SideIn, bus channel in SideOut)
    std::vector<float> ch_gain;
    std::vector<uint8_t> ch_mute;
    std::vector<uint8_t> ch_solo;
    bool any_solo = false;

    // look
    bool expanded = false;
    int view = Numbers;
    float expanded_height = 97.0f;
    int expected_w = 0, expected_h = 0;
    float window_s = 3.0f;
    bool dark = true;
    gramsci::Color c_bg, c_border, c_wave, c_text, c_grid, c_header, c_sel, c_clip;
    gramsci::Color c_vu{95, 184, 138, 255};

    // DSP
    float sr = 48000.0f;
    int nsrc = 0;                      // input channels seen by the last DSP setup (0 = never)
    int block = 64;
    int dsp_outs = 0;
    struct Src { const t_sample* v; int n; };
    std::vector<Src> src_vec;
    std::vector<t_sample*> out_vec;
    std::vector<t_sample> scratch;
    std::vector<float> cur, tgt;       // gain from input i to output o: [o * nsrc + i]
    std::vector<int> active;
    int ramp_left = 0;
    bool route_dirty = true;

    // envelope history, written by the DSP and read by the drawing
    std::vector<float> hist;
    std::vector<float> acc;
    int acc_n = 0;
    std::atomic<uint64_t> cols{0};
    std::atomic<uint64_t> last_sound{0};
    uint64_t drawn_cols = 0;

    // meter: peaks since the last GUI tick and the levels shown
    std::vector<float> vu_peak, vu_db;
    double vu_time = 0.0;

    // mouse
    int drag_a = -1, drag_b = -1;
    int drag_gain_ch = -1;
    float drag_gain_y = 0.0f, drag_gain_v0 = 1.0f;
    bool drag_gain_moved = false;
    enum Field { NoField = 0, FirstField = 1, CountField = 2, OutsField = 3 };
    int field = NoField;
    float field_x = 0.0f, field_y = 0.0f;
    int field_start = 0, field_value = 0;
    bool field_moved = false;

    t_clock* gui_clock = nullptr;
    t_clock* info_clock = nullptr;
    int reported_nsrc = 0;

    ~GrBus() {
        stopRenderWorker();
        if (gui_clock) clock_free(gui_clock);
        if (info_clock) clock_free(info_clock);
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        if (dark) {
            c_bg = Color(30, 34, 44, 255);      c_border = Color(55, 62, 78, 255);
            c_wave = Color(111, 143, 224, 255); c_text = Color(150, 160, 180, 255);
            c_grid = Color(48, 55, 70, 180);    c_header = Color(24, 27, 35, 255);
            c_sel = Color(245, 195, 60, 255);   c_clip = Color(230, 60, 70, 255);
            c_vu = Color(95, 184, 138, 255);
        } else {
            c_bg = Color(240, 242, 246, 255);   c_border = Color(195, 200, 210, 255);
            c_wave = Color(60, 95, 190, 255);   c_text = Color(80, 90, 110, 255);
            c_grid = Color(220, 225, 235, 180); c_header = Color(228, 231, 238, 255);
            c_sel = Color(230, 160, 30, 255);   c_clip = Color(210, 50, 60, 255);
            c_vu = Color(58, 148, 112, 255);
        }
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;  c_header = t.surface;  c_border = t.border;
        c_grid = t.grid;
        c_wave = t.wave;  c_text = t.text;  c_clip = t.rec;  c_vu = t.vu;
        const auto& a = t.led;
        const int d = std::abs(a.r - t.wave.r) + std::abs(a.g - t.wave.g) + std::abs(a.b - t.wave.b);
        c_sel = d < 60 ? t.text : a;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        ch_gain.assign(kMaxChan, 1.0f);
        ch_mute.assign(kMaxChan, 0);
        ch_solo.assign(kMaxChan, 0);

        const std::string sd = p.getString("side", Kind == kMci ? "out" : "in");
        const auto sideFloats = p.getFloatList("side");
        auto pos = [&](size_t idx, float def) -> float {
            if (p.positionalCount() > 0) return p.getPositionalFloat(idx, def);
            return idx < sideFloats.size() ? sideFloats[idx] : def;
        };
        side = (sd == "out" || sd == "bus") ? SideOut : SideIn;
        if (side == SideOut) {
            outs = clampi(p.getFloat("channels bus outs outputs", pos(0, 8.0f)), 1, kMaxChan);
            count = clampi(p.getFloat("count", pos(1, 2.0f)), 1, kMaxChan);
            first = clampi(p.getFloat("first", pos(2, 0.0f)), 0, kMaxChan - 1);
        } else {
            count = clampi(p.getFloat("count", pos(0, 2.0f)), 1, kMaxChan);
            first = clampi(p.getFloat("first", pos(1, 0.0f)), 0, kMaxChan - 1);
            outs = clampi(p.getFloat("outs outputs channels bus", 2.0f), 1, kMaxOut);
        }
        all = p.getBool("all", false);
        step = clampi(p.getFloat("step", 0.0f), 0, kMaxChan);
        mix = p.getString("mode", "direct") == "mix";
        wrap = p.getBool("wrap", true);
        const std::string nm = p.getString("norm", "power");
        norm = nm == "avg" ? 1 : nm == "none" ? 2 : 0;
        gain = std::max(0.0f, p.getFloat("gain", 1.0f));
        mute = p.getBool("mute", false);
        ramp_ms = std::clamp(p.getFloat("ramp", 10.0f), 0.0f, 10000.0f);
        split = p.getBool("split", false);
        ins = clampi(p.getFloat("ins inlets", 0.0f), 0, kMaxInlets);
        if (ins < 2) ins = 0;

        expanded = p.getBool("expanded expand", false);
        const std::string vw = p.getString("view", "numbers");
        view = vw == "vu" ? Vu : vw == "wave" ? Wave : Numbers;
        window_s = std::clamp(p.getFloat("window", 3.0f), 0.1f, 60.0f);
        setGuiFps(std::clamp(p.getFloat("guifps fps", 20.0f), 1.0f, 120.0f));
        sr = std::max(1.0f, sys_getsr());

        const float w = p.getFloat("width w", 280.0f);
        const float h = p.getFloat("height h", 97.0f);
        if (h >= kMinExpanded) expanded_height = h;

        setTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);

        const bool hasOutsArg = p.has("outs") || p.has("outputs") || p.has("channels") || p.has("bus");
        const int wantedSplit = (side == SideOut || mix || hasOutsArg) ? outs : count;
        const int initSigOuts = split ? std::clamp(wantedSplit, 1, kMaxOut) : 1;
        if (split) outs = initSigOuts;
        createDspOutlets(initSigOuts, 1);
        if (ins > 0) {
            hdr.siginlets = ins;
            for (int i = 1; i < ins; ++i) inlet_new(&hdr.pd, &hdr.pd.ob_pd, &s_signal, &s_signal);
        }
        hdr.inlets = std::max(1, ins);
        setResizable(true, static_cast<int>(kMinWidth), static_cast<int>(kCompactH), false);
        sizeTo(w, expanded ? expanded_height : kCompactH);
        if (side == SideOut) sizeLevels(outs);
        vu_time = clock_getlogicaltime();

        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrBus::onGuiTick));
        info_clock = clock_new(this, reinterpret_cast<t_method>(&GrBus::onInfoTick));
        clock_delay(gui_clock, 1000.0 / static_cast<double>(guiFps()));
    }

    // -------------------------------------------------------------------- DSP
    int displayCount() const { return side == SideOut ? outs : nsrc; }

    int outputsWanted() const {
        if (split) return std::max(1, hdr.sigoutlets);
        if (side == SideOut) return outs;
        return mix ? outs : all ? std::max(nsrc, 1) : count;
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0f;
        const int inlets = hdr.siginlets;
        block = sp[0]->s_n;
        src_vec.clear();
        int total = 0;
        for (int k = 0; k < inlets; ++k) {
            const int n = std::clamp(sp[k]->s_nchans, 1, kMaxChan - total);
            if (total + n > kMaxChan || n < 1) break;
            src_vec.push_back({sp[k]->s_vec, n});
            total += n;
        }
        const int prevNsrc = nsrc;
        nsrc = std::max(total, 1);
        const int sigOutlets = hdr.sigoutlets;
        dsp_outs = split ? sigOutlets : side == SideOut ? outs : mix ? outs : all ? nsrc : count;
        out_vec.assign(static_cast<size_t>(dsp_outs), nullptr);
        if (split) {
            for (int k = 0; k < sigOutlets; ++k) {
                signal_setmultiout(&sp[inlets + k], 1);
                out_vec[static_cast<size_t>(k)] = sp[inlets + k]->s_vec;
            }
        } else {
            signal_setmultiout(&sp[inlets], dsp_outs);
            for (int k = 0; k < dsp_outs; ++k) out_vec[static_cast<size_t>(k)] = sp[inlets]->s_vec + k * block;
        }
        const int wantDisp = std::max(1, displayCount());
        if (static_cast<int>(vu_peak.size()) != wantDisp || (side == SideIn && nsrc != prevNsrc)) {
            sizeLevels(wantDisp);
            repaint(gramsci::LAYER_ALL);
        }
        scratch.assign(static_cast<size_t>(nsrc) * static_cast<size_t>(block), 0.0f);
        cur.assign(static_cast<size_t>(dsp_outs) * static_cast<size_t>(nsrc), 0.0f);
        tgt = cur;
        active.clear();
        active.reserve(cur.size());
        computeTargets();
        cur = tgt;
        listActive();
        ramp_left = 0;
        route_dirty = false;
        if (nsrc != reported_nsrc) clock_delay(info_clock, 0.0);
        dsp_add(&GrBus::performCallback, 1, this);
    }

    int selectedIn() const { return all ? std::max(nsrc, 1) : count; }
    int selectedOut(int bus) const { return all ? std::max(bus, 1) : std::min(count, std::max(bus, 1)); }
    int selected() const { return side == SideOut ? selectedOut(outs) : selectedIn(); }

    int inputOf(int j) const {
        if (all) return j < nsrc ? j : -1;
        int i = first + j;
        if (wrap && nsrc > 0) i %= nsrc;
        return i < nsrc ? i : -1;
    }

    int outputOf(int j, int bus) const {
        if (all) return j < bus ? j : -1;
        int o = first + j;
        if (wrap && bus > 0) o %= bus;
        return o < bus ? o : -1;
    }

    float stripFactor(int c) const {
        if (c < 0 || c >= kMaxChan) return 1.0f;
        const size_t idx = static_cast<size_t>(c);
        if (ch_mute[idx] || (any_solo && !ch_solo[idx])) return 0.0f;
        return ch_gain[idx];
    }

    void computeTargets() {
        std::fill(tgt.begin(), tgt.end(), 0.0f);
        if (mute || nsrc <= 0 || dsp_outs <= 0) return;
        const size_t N = static_cast<size_t>(nsrc);

        if (side == SideOut) {
            const int bus = dsp_outs;
            const int size = selectedOut(bus);
            if (!mix) {
                for (int j = 0; j < std::min(size, nsrc); ++j) {
                    const int o = outputOf(j, bus);
                    if (o >= 0) tgt[static_cast<size_t>(o) * N + static_cast<size_t>(j)] = gain * stripFactor(o);
                }
                return;
            }
            for (int j = 0; j < size; ++j) {
                const int o = outputOf(j, bus);
                if (o < 0) continue;
                const int start = j < nsrc ? j : j % nsrc;
                const int stride = nsrc >= size ? size : nsrc;
                int sounding = 0;
                for (int i = start; i < nsrc; i += stride) ++sounding;
                const float g = gain * stripFactor(o) * (norm == 0 ? 1.0f / std::sqrt(static_cast<float>(sounding))
                                                         : norm == 1 ? 1.0f / static_cast<float>(sounding) : 1.0f);
                for (int i = start; i < nsrc; i += stride) tgt[static_cast<size_t>(o) * N + static_cast<size_t>(i)] += g;
            }
            return;
        }

        const int size = selectedIn();
        if (!mix) {
            for (int o = 0; o < std::min(dsp_outs, size); ++o) {
                const int i = inputOf(o);
                if (i >= 0) tgt[static_cast<size_t>(o) * N + static_cast<size_t>(i)] = gain * stripFactor(i);
            }
            return;
        }
        for (int o = 0; o < dsp_outs; ++o) {
            const int start = o < size ? o : o % size;
            const int stride = size >= dsp_outs ? dsp_outs : size;
            int sounding = 0;
            for (int j = start; j < size; j += stride) sounding += inputOf(j) >= 0;
            if (sounding == 0) continue;
            const float g = gain * (norm == 0 ? 1.0f / std::sqrt(static_cast<float>(sounding))
                                    : norm == 1 ? 1.0f / static_cast<float>(sounding) : 1.0f);
            for (int j = start; j < size; j += stride) {
                const int i = inputOf(j);
                if (i >= 0) tgt[static_cast<size_t>(o) * N + static_cast<size_t>(i)] += g * stripFactor(i);
            }
        }
    }

    void listActive() {
        active.clear();
        for (size_t k = 0; k < cur.size(); ++k)
            if (cur[k] != 0.0f || tgt[k] != 0.0f) active.push_back(static_cast<int>(k));
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrBus*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const int n = block;
        size_t at = 0;
        for (const Src& s : src_vec) {
            const size_t len = static_cast<size_t>(s.n) * static_cast<size_t>(n);
            std::memcpy(scratch.data() + at, s.v, len * sizeof(t_sample));
            at += len;
        }
        if (route_dirty) {
            route_dirty = false;
            computeTargets();
            ramp_left = static_cast<int>(ramp_ms * 0.001f * sr);
            if (ramp_left <= 0) cur = tgt;
            listActive();
        }
        for (t_sample* v : out_vec) std::fill(v, v + n, 0.0f);

        const bool fading = ramp_left > 0;
        const int fade_n = fading ? std::min(n, ramp_left) : 0;
        const float done = fading ? static_cast<float>(fade_n) / static_cast<float>(ramp_left) : 1.0f;
        for (const int route : active) {
            const size_t k = static_cast<size_t>(route);
            const int o = route / nsrc, i = route % nsrc;
            t_sample* out = out_vec[static_cast<size_t>(o)];
            const float a = cur[k], b = tgt[k];
            const t_sample* in = scratch.data() + static_cast<size_t>(i) * static_cast<size_t>(n);
            if (!fading || a == b) {
                for (int s = 0; s < n; ++s) out[s] += a * in[s];
                continue;
            }
            const float end = a + (b - a) * done;
            const float inc = (end - a) / static_cast<float>(fade_n);
            float g = a;
            for (int s = 0; s < fade_n; ++s) { g += inc; out[s] += g * in[s]; }
            for (int s = fade_n; s < n; ++s) out[s] += end * in[s];
            cur[k] = end;
        }
        if (fading) {
            ramp_left -= fade_n;
            if (ramp_left <= 0) {
                cur = tgt;
                listActive();
            }
        }
        if (expanded && view != Numbers) follow(n);
    }

    void follow(int n) {
        const int cnt = side == SideOut ? std::min(dsp_outs, static_cast<int>(acc.size()))
                                        : std::min(nsrc, static_cast<int>(acc.size()));
        for (int i = 0; i < cnt; ++i) {
            const t_sample* sig = side == SideOut ? out_vec[static_cast<size_t>(i)]
                                                  : scratch.data() + static_cast<size_t>(i) * static_cast<size_t>(n);
            float pk = acc[static_cast<size_t>(i)];
            for (int s = 0; s < n; ++s) pk = std::max(pk, static_cast<float>(std::fabs(sig[s])));
            acc[static_cast<size_t>(i)] = pk;
        }
        if (view == Vu) {
            for (int i = 0; i < cnt; ++i) {
                vu_peak[static_cast<size_t>(i)] = std::max(vu_peak[static_cast<size_t>(i)], acc[static_cast<size_t>(i)]);
                acc[static_cast<size_t>(i)] = 0.0f;
            }
            return;
        }
        acc_n += n;
        const int len = std::max(1, static_cast<int>(sr * window_s / kCols));
        if (acc_n < len) return;
        acc_n = 0;
        const uint64_t c = cols.load(std::memory_order_relaxed);
        bool sound = false;
        for (int i = 0; i < cnt; ++i) {
            const float pk = acc[static_cast<size_t>(i)];
            hist[static_cast<size_t>(i) * kCols + c % kCols] = pk;
            sound = sound || pk > 0.001f;
            acc[static_cast<size_t>(i)] = 0.0f;
        }
        if (sound) last_sound.store(c + 1, std::memory_order_relaxed);
        cols.store(c + 1, std::memory_order_release);
    }

    // ---------------------------------------------------------------- drawing
    bool routed(int ch, int& peer) const {
        if (side == SideOut) {
            int j = -1, size = selected();
            if (drag_a >= 0 && drag_a != drag_b) {
                const int lo = std::min(drag_a, drag_b), hi = std::max(drag_a, drag_b);
                size = hi - lo + 1;
                if (ch >= lo && ch <= hi) j = ch - lo;
            } else if (all) {
                j = ch;
            } else {
                int k = ch - first;
                if (wrap && outs > 0) k = (k % outs + outs) % outs;
                if (k >= 0 && k < size) j = k;
            }
            if (j < 0) return false;
            peer = mix ? kMixed : (nsrc == 0 || j < nsrc) ? j : -1;
            return true;
        }
        int j = -1, size = selected();
        if (drag_a >= 0 && drag_a != drag_b) {
            const int lo = std::min(drag_a, drag_b), hi = std::max(drag_a, drag_b);
            size = hi - lo + 1;
            if (ch >= lo && ch <= hi) j = ch - lo;
        } else if (all) {
            j = ch;
        } else {
            int k = ch - first;
            if (wrap && nsrc > 0) k = (k % nsrc + nsrc) % nsrc;
            if (k >= 0 && k < count) j = k;
        }
        if (j < 0) return false;
        const int n = split ? std::max(1, hdr.sigoutlets) : mix ? outs : size;
        peer = mix ? j % n : j < n ? j : -1;
        return true;
    }

    struct Bar { float first, count, all, total, direct, mix, outs, mute; };
    static constexpr float kFieldW = 30.0f;

    Bar bar() const {
        const float W = static_cast<float>(width());
        Bar B{};
        B.first = 42.0f;
        B.count = B.first + kFieldW + 2.0f;
        B.all = B.count + kFieldW + 10.0f;
        B.total = B.all + 12.0f;
        B.mute = W - 14.0f;
        B.outs = B.mute - 11.0f - kFieldW;
        B.mix = B.outs - 11.0f;
        B.direct = B.mix - 18.0f;
        return B;
    }

    void drawField(gramsci::Graphics& g, float x, float cy, const char* icon, int value, bool active) {
        g.setColor(c_text.withAlpha(active ? 0.9f : 0.4f));
        g.drawLucideIcon(icon, x, cy - 5.5f, 11.0f, 1.3f, false);
        const std::string v = std::to_string(value);
        g.setColor(active ? c_sel : c_text.withAlpha(0.55f));
        drawTextCY(g, v, x + 13.0f, cy, textWidth(v, 9.5f) + 4.0f, 9.5f);
    }

    void drawToggle(gramsci::Graphics& g, float centre, float cy, const char* icon, bool on, const gramsci::Color& lit) {
        if (on) {
            g.setColor(lit.withAlpha(0.22f));
            g.fillRoundedRect(centre - 8.0f, cy - 8.0f, 16.0f, 16.0f, 4.0f);
        }
        g.setColor(on ? lit : c_text.withAlpha(0.6f));
        g.drawLucideIcon(icon, centre - 6.0f, cy - 6.0f, 12.0f, 1.4f, false);
    }

    void drawHeader(gramsci::Graphics& g) {
        const float W = static_cast<float>(width());
        const float title_cy = kTitleH * 0.5f;
        const float cy = kTitleH + (kHeaderH - kTitleH) * 0.5f;
        g.setColor(c_border.withAlpha(0.5f));
        g.drawLine(1.0f, kTitleH, W - 1.0f, kTitleH, 1.0f);
        drawObjectName(g, kName, 8.0f, title_cy, 8.5f, c_text, c_header);
        const Bar B = bar();
        g.setColor(c_text);
        g.drawLucideIcon("chevron-left", 5.0f, cy - 7.0f, 14.0f, 1.6f, false);
        g.drawLucideIcon("chevron-right", 22.0f, cy - 7.0f, 14.0f, 1.6f, false);
        auto pending = [this](int which, int value) { return field == which && field_moved ? field_value : value; };

        const int totalDisp = side == SideOut ? outs : nsrc;
        const int shownFirst = all ? 0 : (wrap && totalDisp > 0 ? first % totalDisp : first);
        drawField(g, B.first, cy, "arrow-right-from-line", shownFirst, !all);
        drawField(g, B.count, cy, "rows-3", pending(CountField, (all && totalDisp == 0) ? count : selected()), true);
        drawToggle(g, B.all, cy, "check-check", all, c_sel);
        if (side == SideIn && nsrc > 0) {
            const std::string t = "/ " + std::to_string(nsrc);
            const float tw = textWidth(t, 8.5f);
            if (B.total + tw <= B.direct - 10.0f) {
                g.setColor(c_text.withAlpha(0.75f));
                drawTextCY(g, t, B.total, cy, tw + 4.0f, 8.5f);
            }
        }

        drawToggle(g, B.direct, cy, "move-right", !mix, c_sel);
        drawToggle(g, B.mix, cy, "merge-down", mix, c_sel);
        const bool outsActive = side == SideOut ? !split : (mix && !split);
        drawField(g, B.outs, cy, "log-out", pending(OutsField, outputsWanted()), outsActive);
        drawToggle(g, B.mute, cy, mute ? "volume-x" : "volume-2", mute, c_clip);

        g.setColor(c_text.withAlpha(0.75f));
        const float d = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, title_cy + d, W - 11.0f, title_cy - d, 1.4f);
        g.drawLine(W - 11.0f, title_cy - d, W - 8.0f, title_cy + d, 1.4f);
    }

    struct Grid {
        float x = 0, y = 0, cw = 1, ch = 1;
        int cols = 1, rows = 1;
        bool byRow = false;
    };

    Grid grid() const {
        Grid G;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const int n = std::max(1, displayCount());
        G.x = 5.0f;
        G.y = kHeaderH + 3.0f;
        const float w = std::max(10.0f, W - 10.0f), h = std::max(4.0f, H - G.y - 4.0f);
        if (view == Numbers) {
            G.byRow = true;
            float best = 0.0f, even = 0.0f;
            int bestCols = 1, evenCols = 0;
            for (int c = 2; c <= std::min(n, 64); c *= 2) {
                const float size = std::min(w / static_cast<float>(c) / 1.5f, h / static_cast<float>((n + c - 1) / c));
                if (size > best + 0.01f) { best = size; bestCols = c; }
                if (n % c == 0 && size > even + 0.01f) { even = size; evenCols = c; }
            }
            G.cols = evenCols > 0 && even >= 0.7f * best ? evenCols : bestCols;
            G.rows = (n + G.cols - 1) / G.cols;
        } else if (view == Vu) {
            const int widest = std::max(1, static_cast<int>(w / 60.0f));
            int rows = 0;
            for (int r = 2; r <= 64; r *= 2)
                if (h / static_cast<float>(std::min(r, n)) >= 10.0f) rows = std::min(r, n);
            if (rows > 0 && (n + rows - 1) / rows <= widest) {
                G.cols = (n + rows - 1) / rows;
                G.rows = rows;
            } else {
                G.cols = widest;
                G.rows = (n + G.cols - 1) / G.cols;
            }
        } else {
            G.rows = n;
        }
        G.cw = w / static_cast<float>(G.cols);
        G.ch = h / static_cast<float>(G.rows);
        return G;
    }

    static void cellOrigin(const Grid& G, int c, float& x, float& y) {
        const int col = G.byRow ? c % G.cols : c / G.rows;
        const int row = G.byRow ? c / G.cols : c % G.rows;
        x = G.x + static_cast<float>(col) * G.cw;
        y = G.y + static_cast<float>(row) * G.ch;
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, (expanded ? kHeaderH : H) - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, kHeaderH, W - 1.0f, kHeaderH, 1.0f);
        }
        drawHeader(g);
        if (expanded) drawChannels(g);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    void drawChannels(gramsci::Graphics& g) {
        const int n = displayCount();
        if (n <= 0) {
            const float W = static_cast<float>(width()), H = static_cast<float>(height());
            const std::string t = "turn DSP on to see the channels";
            const float tw = textWidth(t, 8.5f);
            g.setColor(c_text.withAlpha(0.7f));
            drawTextCY(g, t, std::max(4.0f, (W - tw) * 0.5f), (kHeaderH + H) * 0.5f, tw + 4.0f, 8.5f);
            return;
        }
        const Grid G = grid();
        for (int c = 0; c < n; ++c) {
            float x = 0, y = 0;
            cellOrigin(G, c, x, y);
            int peer = -1;
            const bool on = routed(c, peer);
            if (view == Numbers) drawNumber(g, G, x, y, c, on, peer);
            else drawLane(g, G, x, y, c, on, peer);
        }
    }

    std::string peerLabel(int peer) const {
        if (side == SideOut) return peer == kMixed ? "<*" : "<" + std::to_string(peer);
        return ">" + std::to_string(peer);
    }

    void drawNumber(gramsci::Graphics& g, const Grid& G, float x, float y, int c, bool on, int peer) {
        const float w = std::max(1.0f, G.cw - 2.0f), h = std::max(1.0f, G.ch - 2.0f);
        const float left = x + 1.0f, top = y + 1.0f, r = std::min(3.0f, h * 0.25f);
        const bool chMuted = ch_mute[static_cast<size_t>(c)] || (any_solo && !ch_solo[static_cast<size_t>(c)]);
        const gramsci::Color lit = (mute || chMuted) ? c_text : c_sel;
        if (on) {
            g.setColor(lit.withAlpha(chMuted ? 0.08f : 0.2f));
            g.fillRoundedRect(left, top, w, h, r);
            g.setColor(lit.withAlpha(chMuted ? 0.45f : 0.85f));
        } else {
            g.setColor(c_grid);
        }
        if (w > 4.0f && h > 4.0f) g.strokeRoundedRect(left + 0.5f, top + 0.5f, w - 1.0f, h - 1.0f, r, 1.0f);

        // per-strip gain bar along bottom edge when non-unity
        const float cg = ch_gain[static_cast<size_t>(c)];
        if (std::abs(cg - 1.0f) > 0.01f && w > 6.0f && h > 6.0f) {
            const float gf = std::clamp(cg / 2.0f, 0.0f, 1.0f);
            g.setColor(c_vu.withAlpha(0.7f));
            g.fillRect(left + 1.0f, top + h - 2.5f, (w - 2.0f) * gf, 1.5f);
        }

        const std::string in = std::to_string(c);
        const bool showPeer = side == SideOut ? (on && peer != -1) : (on && peer >= 0);
        const std::string out = showPeer ? peerLabel(peer) : "";
        const bool two = !out.empty() && h >= 22.0f;
        float fs = std::clamp(two ? h * 0.38f : h * 0.62f, 6.0f, 12.0f);
        while (fs > 6.0f && textWidth(in, fs) > w - 3.0f) fs -= 0.5f;
        if (h < 6.0f || textWidth(in, fs) > w) return;
        const float fo = std::max(6.0f, fs - 2.0f);
        const gramsci::Color ink = on ? lit : c_text.withAlpha(chMuted ? 0.35f : 0.65f);
        const float iw = textWidth(in, fs), ow = out.empty() ? 0.0f : textWidth(out, fo);
        const float cx = left + w * 0.5f, cy = top + h * 0.5f;
        g.setColor(ink);
        if (two) {
            drawTextCY(g, in, cx - iw * 0.5f, cy - fo * 0.6f, iw + 4.0f, fs);
            g.setColor(c_text);
            drawTextCY(g, out, cx - ow * 0.5f, cy + fs * 0.6f, ow + 4.0f, fo);
        } else if (!out.empty() && iw + ow + 5.0f <= w) {
            const float from = cx - (iw + ow + 2.0f) * 0.5f;
            drawTextCY(g, in, from, cy, iw + 4.0f, fs);
            g.setColor(c_text);
            drawTextCY(g, out, from + iw + 2.0f, cy, ow + 4.0f, fo);
        } else {
            drawTextCY(g, in, cx - iw * 0.5f, cy, iw + 4.0f, fs);
        }
        if (w >= 18.0f && h >= 14.0f) {
            if (ch_mute[static_cast<size_t>(c)]) {
                g.setColor(c_clip);
                drawTextCY(g, "M", left + 2.0f, top + 5.0f, 10.0f, 6.5f);
            }
            if (ch_solo[static_cast<size_t>(c)]) {
                g.setColor(c_sel);
                drawTextCY(g, "S", left + w - 9.0f, top + 5.0f, 10.0f, 6.5f);
            }
        }
    }

    void drawLane(gramsci::Graphics& g, const Grid& G, float x, float y, int c, bool on, int peer) {
        const bool labels = G.ch >= 8.5f;
        const float sideW = labels ? (view == Vu ? 17.0f : 22.0f) : 5.0f;
        const float lx = x + sideW, lw = std::max(4.0f, G.cw - 2.0f * sideW), mid = y + G.ch * 0.5f;
        const bool chMuted = ch_mute[static_cast<size_t>(c)] || (any_solo && !ch_solo[static_cast<size_t>(c)]);
        if (on) {
            if (view == Wave) {
                g.setColor(c_sel.withAlpha(chMuted ? 0.06f : 0.16f));
                g.fillRect(x, y, G.cw, std::max(1.0f, G.ch - 0.5f));
            }
            g.setColor((mute || chMuted) ? c_text : c_sel);
            g.fillRect(x, y + 0.5f, 2.0f, std::max(1.0f, G.ch - 1.0f));
        }
        if (view == Vu) {
            const gramsci::Color vuSig = on && !mute && !chMuted ? c_vu : c_vu.withAlpha(0.35f);
            const float t = std::clamp(G.ch * 0.3f, 1.0f, 3.0f);
            g.setColor(c_grid);
            g.fillRect(lx, mid - t * 0.5f, lw, t);
            const float db = c < static_cast<int>(vu_db.size()) ? vu_db[static_cast<size_t>(c)] : -200.0f;
            const float frac = std::clamp((db - kFloorDb) / -kFloorDb, 0.0f, 1.0f);
            if (frac > 0.0f) {
                g.setColor(db >= -0.01f ? c_clip : vuSig);
                g.fillRect(lx, mid - t * 0.5f, lw * frac, t);
            }
        } else {
            const gramsci::Color signal = on && !mute && !chMuted ? c_wave : c_wave.withAlpha(0.35f);
            drawEnvelope(g, c, lx, mid, lw, G.ch, signal);
        }
        if (labels) {
            std::string s = std::to_string(c);
            if (ch_mute[static_cast<size_t>(c)]) s += "M";
            else if (ch_solo[static_cast<size_t>(c)]) s += "S";
            g.setColor(on ? (chMuted ? c_text.withAlpha(0.55f) : c_sel) : c_text.withAlpha(0.75f));
            drawTextCY(g, s, x + 4.0f, mid, 24.0f, 7.5f);
            const bool showPeer = side == SideOut ? (on && peer != -1) : (on && peer >= 0);
            if (showPeer) {
                const std::string d = side == SideOut ? peerLabel(peer) : std::to_string(peer);
                g.setColor(c_text);
                drawTextCY(g, d, x + G.cw - 3.0f - textWidth(d, 7.5f), mid, 20.0f, 7.5f);
            }
        }
    }

    void drawEnvelope(gramsci::Graphics& g, int c, float x, float mid, float w, float laneH, const gramsci::Color& color) {
        if (static_cast<size_t>(c + 1) * kCols > hist.size()) return;
        const uint64_t total = cols.load(std::memory_order_acquire);
        const int n = std::max(1, displayCount());
        const float pitch = n > 16 ? 2.0f : 1.0f;
        const int steps = std::max(1, static_cast<int>(w / pitch));
        if (laneH >= 3.0f) {
            g.setColor(c_grid);
            g.drawLine(x, mid, x + w, mid, 1.0f);
        }
        g.setColor(color);
        const float half = std::max(0.5f, laneH * 0.5f - 0.5f);
        const float* h = hist.data() + static_cast<size_t>(c) * kCols;
        for (int k = 0; k < steps; ++k) {
            const int64_t a = static_cast<int64_t>(total) - kCols + (static_cast<int64_t>(k) * kCols) / steps;
            const int64_t b = static_cast<int64_t>(total) - kCols + (static_cast<int64_t>(k + 1) * kCols) / steps;
            float pk = 0.0f;
            for (int64_t j = std::max<int64_t>(0, a); j < std::max(b, a + 1); ++j)
                if (j >= 0) pk = std::max(pk, h[static_cast<uint64_t>(j) % kCols]);
            if (pk <= 0.001f) continue;
            const float v = std::clamp(1.0f - toDb(pk) / kFloorDb, 0.0f, 1.0f) * half;
            const float px = x + static_cast<float>(k) * pitch + 0.5f;
            g.drawLine(px, mid - std::max(0.5f, v), px, mid + std::max(0.5f, v), 1.0f);
        }
    }

    // ------------------------------------------------------------------ mouse
    int channelAt(float x, float y) const {
        const Grid G = grid();
        const int n = std::max(1, displayCount());
        const int col = clampi(std::floor((x - G.x) / G.cw), 0, G.cols - 1);
        const int row = clampi(std::floor((y - G.y) / G.ch), 0, G.rows - 1);
        return clampi(static_cast<float>(G.byRow ? row * G.cols + col : col * G.rows + row), 0, n - 1);
    }

    void mousePressed(float x, float y, int, int mods) {
        drag_a = drag_b = -1;
        drag_gain_ch = -1;
        field = NoField;
        if (!expanded || y < kHeaderH) {
            if (y >= kTitleH) pressBar(x, y);
            else if (!expanded || x >= static_cast<float>(width()) - 23.0f) setExpanded(!expanded);
            return;
        }
        const int n = displayCount();
        if (n <= 0) return;
        const int ch = channelAt(x, y);
        const bool shift = (mods & 1) != 0;
        const bool alt = (mods & (Base::isPlugDataBackend() ? 4 : 2)) != 0;
        if (shift) {
            drag_gain_ch = ch;
            drag_gain_y = y;
            drag_gain_v0 = ch_gain[static_cast<size_t>(ch)];
            drag_gain_moved = false;
            return;
        }
        if (alt) {
            setChSolo(ch, ch_solo[static_cast<size_t>(ch)] == 0);
            return;
        }
        drag_a = drag_b = ch;
        repaint(gramsci::LAYER_ALL);
    }

    void pressBar(float x, float y) {
        const Bar B = bar();
        auto button = [x](float centre) { return x >= centre - 9.0f && x < centre + 9.0f; };
        auto inField = [x](float left) { return x >= left - 1.0f && x < left + kFieldW; };
        if (x < 20.5f) shift(-1);
        else if (x < 39.0f) shift(1);
        else if (button(B.mute)) setMute(!mute);
        else if (inField(B.first)) startField(FirstField, x, y, first);
        else if (inField(B.count)) startField(CountField, x, y, selected());
        else if (button(B.all)) setSelection(!all, first, count);
        else if (button(B.direct)) setMix(false);
        else if (button(B.mix)) setMix(true);
        else if (inField(B.outs)) {
            if (!split && (side == SideOut || mix)) startField(OutsField, x, y, outs);
        }
        else if (!expanded) setExpanded(true);
    }

    void startField(Field which, float x, float y, int value) {
        field = which;
        field_x = x;
        field_y = y;
        field_start = field_value = value;
        field_moved = false;
    }

    void dragField(float x, float y) {
        const int steps = static_cast<int>(std::lround(((x - field_x) - (y - field_y)) / 6.0f));
        if (steps == 0 && !field_moved) return;
        field_moved = true;
        const int disp = displayCount();
        const int lim = disp > 0 ? disp : kMaxChan;
        if (field == FirstField) {
            setSelection(false, disp > 0 ? within(field_start + steps) : std::clamp(field_start + steps, 0, kMaxChan - 1), count);
            return;
        }
        const int hi = field == CountField ? lim : (side == SideOut ? kMaxChan : kMaxOut);
        field_value = std::clamp(field_start + steps, 1, hi);
        repaint(gramsci::LAYER_ALL);
    }

    void clickField() {
        const int disp = displayCount();
        if (field == FirstField) {
            setSelection(false, disp > 0 && first + 1 >= disp ? 0 : first + 1, count);
            return;
        }
        const int most = field == CountField ? std::max(disp > 0 ? disp : 16, 1) : (side == SideOut ? 64 : 16);
        int next = 1;
        while (next <= field_start) next *= 2;
        if (next > most) next = 1;
        if (field == CountField) setSelection(false, first, next);
        else setOuts(next);
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (drag_gain_ch >= 0) {
            const float dy = drag_gain_y - y;
            if (!drag_gain_moved && std::abs(dy) < 3.0f) return;
            drag_gain_moved = true;
            float g = std::clamp(drag_gain_v0 + dy * 0.02f, 0.0f, 4.0f);
            if (std::abs(g - 1.0f) < 0.04f) g = 1.0f;
            setChGain(drag_gain_ch, g);
            return;
        }
        if (field != NoField) {
            dragField(x, y);
            return;
        }
        if (drag_a < 0) return;
        const int b = channelAt(x, y);
        if (b == drag_b) return;
        drag_b = b;
        repaint(gramsci::LAYER_ALL);
    }

    void mouseReleased(float, float, int) {
        if (drag_gain_ch >= 0) {
            const int ch = drag_gain_ch;
            drag_gain_ch = -1;
            if (!drag_gain_moved) setChMute(ch, ch_mute[static_cast<size_t>(ch)] == 0);
            return;
        }
        if (field != NoField) {
            if (!field_moved) clickField();
            else if (field == CountField) setSelection(false, first, field_value);
            else if (field == OutsField) setOuts(field_value);
            field = NoField;
            repaint(gramsci::LAYER_ALL);
            return;
        }
        if (drag_a < 0) return;
        const int a = drag_a, b = drag_b;
        drag_a = drag_b = -1;
        if (a == b) setSelection(false, a, count);
        else setSelection(false, std::min(a, b), std::abs(a - b) + 1);
        repaint(gramsci::LAYER_ALL);
    }

    // ---------------------------------------------------------------- changes
    void report(const char* selector, const t_atom& a) {
        if (restoringState()) return;
        t_atom copy = a;
        outletAnything(ctrlOutlet(), gensym(selector), 1, &copy);
    }

    void changed(const char* selector, float value) {
        route_dirty = true;
        repaint(gramsci::LAYER_ALL);
        t_atom a;
        SETFLOAT(&a, value);
        report(selector, a);
    }

    void updateGraph() {
        if (dsp_outs > 0 && outputsWanted() != dsp_outs) canvas_update_dsp();
    }

    void setSide(int nextSide) {
        nextSide = (nextSide == SideOut) ? SideOut : SideIn;
        if (nextSide == side) return;
        side = nextSide;
        route_dirty = true;
        sizeLevels(std::max(1, displayCount()));
        repaint(gramsci::LAYER_ALL);
        updateGraph();
    }

    void setSelection(bool newAll, int newFirst, int newCount) {
        newFirst = std::clamp(newFirst, 0, kMaxChan - 1);
        newCount = std::clamp(newCount, 1, kMaxChan);
        const bool a = newAll != all, f = newFirst != first, c = newCount != count;
        all = newAll;
        first = newFirst;
        count = newCount;
        if (a) changed("all", all ? 1.0f : 0.0f);
        if (f) changed("first", static_cast<float>(first));
        if (c) changed("count", static_cast<float>(count));
        if (side == SideIn && (a || c)) updateGraph();
    }

    void setOuts(int v) {
        v = std::clamp(v, 1, side == SideOut ? kMaxChan : kMaxOut);
        if (v == outs) return;
        if (split) {
            pd_error(&hdr.pd, "[%s] with @split 1 the number of outputs is fixed (%d outlets)", kName, hdr.sigoutlets);
            return;
        }
        outs = v;
        if (side == SideOut) {
            sizeLevels(outs);
            changed("channels", static_cast<float>(outs));
        } else {
            changed("outs", static_cast<float>(outs));
        }
        updateGraph();
    }

    void setMute(bool on) {
        if (on == mute) return;
        mute = on;
        changed("mute", mute ? 1.0f : 0.0f);
    }

    void setMix(bool on) {
        if (on == mix) return;
        mix = on;
        route_dirty = true;
        repaint(gramsci::LAYER_ALL);
        t_atom a;
        SETSYMBOL(&a, gensym(mix ? "mix" : "direct"));
        report("mode", a);
        if (side == SideIn) updateGraph();
    }

    void setChGain(int ch, float v) {
        if (ch < 0 || ch >= kMaxChan) return;
        ch_gain[static_cast<size_t>(ch)] = std::max(0.0f, v);
        route_dirty = true;
        repaint(gramsci::LAYER_ALL);
    }

    void setChMute(int ch, bool on) {
        if (ch < 0 || ch >= kMaxChan) return;
        ch_mute[static_cast<size_t>(ch)] = on ? 1 : 0;
        route_dirty = true;
        repaint(gramsci::LAYER_ALL);
    }

    void recomputeSolo() {
        any_solo = false;
        for (uint8_t s : ch_solo) if (s) { any_solo = true; break; }
    }

    void setChSolo(int ch, bool on) {
        if (ch < 0 || ch >= kMaxChan) return;
        ch_solo[static_cast<size_t>(ch)] = on ? 1 : 0;
        recomputeSolo();
        route_dirty = true;
        repaint(gramsci::LAYER_ALL);
    }

    void clearStrips() {
        std::fill(ch_gain.begin(), ch_gain.end(), 1.0f);
        std::fill(ch_mute.begin(), ch_mute.end(), 0);
        std::fill(ch_solo.begin(), ch_solo.end(), 0);
        any_solo = false;
        route_dirty = true;
        repaint(gramsci::LAYER_ALL);
    }

    int within(int v) const {
        const int n = displayCount();
        if (n <= 0) return std::max(0, v);
        return wrap ? (v % n + n) % n : std::clamp(v, 0, n - 1);
    }

    void shift(int dir) {
        const int s = step > 0 ? step : std::max(count, 1);
        const int n = displayCount();
        int v;
        if (all) {
            v = dir > 0 || n <= 0 ? 0 : ((n - 1) / s) * s;
        } else if (wrap && n > 0) {
            v = within(first + dir * s);
        } else {
            v = first + dir * s;
            if (n > 0) {
                if (v >= n) v = 0;
                else if (v < 0) v = first > 0 ? 0 : ((n - 1) / s) * s;
            }
        }
        setSelection(false, std::max(0, v), count);
    }

    void sizeTo(float w, float h) {
        setSize(w, h);
        expected_w = width();
        expected_h = height();
    }

    void setExpanded(bool on) {
        expanded = on;
        resetLevels();
        sizeTo(static_cast<float>(width()), expanded ? expanded_height : kCompactH);
        repaint(gramsci::LAYER_ALL);
    }

    void onResized(int w, int h) {
        if (w == expected_w && h == expected_h) return;
        expected_w = w;
        expected_h = h;
        expanded = h > static_cast<int>(kCompactH) + 10;
        if (expanded) {
            expanded_height = std::max(static_cast<float>(h), kMinExpanded);
            if (expanded_height > static_cast<float>(h)) sizeTo(static_cast<float>(w), expanded_height);
        }
        repaint(gramsci::LAYER_ALL);
    }

    // --------------------------------------------------------------- messages
    void onBang(int) { emitState(); }

    void onFloat(int, float f) { setSelection(false, clampi(f, 0, kMaxChan - 1), count); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "next") shift(1);
        else if (sel == "prev") shift(-1);
        else if (sel == "range") {
            if (argc < 2) return;
            const int a = clampi(num(0, 0.0f), 0, kMaxChan - 1), b = clampi(num(1, 0.0f), 0, kMaxChan - 1);
            setSelection(false, std::min(a, b), std::abs(a - b) + 1);
        }
        else if (sel == "expand") setExpanded(argc == 0 || num(0, 1.0f) != 0.0f);
        else if (sel == "collapse") setExpanded(false);
        else if (sel == "chgain" && argc >= 2) setChGain(clampi(num(0, 0.0f), 0, kMaxChan - 1), num(1, 1.0f));
        else if (sel == "chgaindb" && argc >= 2) {
            const float db = num(1, 0.0f);
            setChGain(clampi(num(0, 0.0f), 0, kMaxChan - 1), db <= -120.0f ? 0.0f : std::pow(10.0f, db * 0.05f));
        }
        else if (sel == "chmute" && argc >= 2) setChMute(clampi(num(0, 0.0f), 0, kMaxChan - 1), num(1, 1.0f) != 0.0f);
        else if (sel == "solo") {
            if (argc == 0 || (argc == 1 && ((argv[0].a_type == A_SYMBOL && atom_getsymbol(argv) == gensym("clear")) || num(0, 1.0f) == 0.0f))) {
                std::fill(ch_solo.begin(), ch_solo.end(), 0);
                any_solo = false;
                route_dirty = true;
                repaint(gramsci::LAYER_ALL);
            } else if (argc >= 1) {
                setChSolo(clampi(num(0, 0.0f), 0, kMaxChan - 1), num(1, 1.0f) != 0.0f);
            }
        }
        else if (sel == "reset") clearStrips();
        else if (!setParam(sel, argc, argv))
            pd_error(&hdr.pd, "[%s] unknown message: %s", kName, sel.c_str());
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](int i, float d) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        const bool keepAll = restoringState() && all;
        if (sel == "side") {
            setSide(gramsci::choiceIndex(argc, argv, {"in", "out"}, side));
        }
        else if (sel == "first") setSelection(keepAll, clampi(num(0, 0.0f), 0, kMaxChan - 1), count);
        else if (sel == "count") setSelection(keepAll, first, clampi(num(0, 2.0f), 1, kMaxChan));
        else if (sel == "all") setSelection(num(0, 1.0f) != 0.0f, first, count);
        else if (sel == "outs" || sel == "channels") setOuts(clampi(num(0, side == SideOut ? 8.0f : 2.0f), 1, kMaxChan));
        else if (sel == "mode") {
            const bool former = argc > 0 && argv[0].a_type == A_SYMBOL && atom_getsymbol(argv) == gensym("select");
            setMix(!former && gramsci::choiceIndex(argc, argv, {"direct", "mix"}, mix ? 1 : 0) == 1);
        }
        else if (sel == "step") step = clampi(num(0, 0.0f), 0, kMaxChan);
        else if (sel == "wrap") { wrap = num(0, 1.0f) != 0.0f; route_dirty = true; }
        else if (sel == "norm") { norm = gramsci::choiceIndex(argc, argv, {"power", "avg", "none"}, 0); route_dirty = true; }
        else if (sel == "gain") {
            if (argc >= 2) setChGain(clampi(num(0, 0.0f), 0, kMaxChan - 1), num(1, 1.0f));
            else { gain = std::max(0.0f, num(0, 1.0f)); route_dirty = true; }
        }
        else if (sel == "mute") {
            if (argc >= 2) setChMute(clampi(num(0, 0.0f), 0, kMaxChan - 1), num(1, 1.0f) != 0.0f);
            else setMute(num(0, 1.0f) != 0.0f);
        }
        else if (sel == "ramp") ramp_ms = std::clamp(num(0, 10.0f), 0.0f, 10000.0f);
        else if (sel == "view") {
            view = gramsci::choiceIndex(argc, argv, {"numbers", "vu", "wave"}, view);
            resetLevels();
        }
        else if (sel == "window") window_s = std::clamp(num(0, 3.0f), 0.1f, 60.0f);
        else if (sel == "guifps" || sel == "fps") { if (num(0, 0.0f) > 0) setGuiFps(std::clamp(num(0, 20.0f), 1.0f, 120.0f)); }
        else if (sel == "expandheight") {
            expanded_height = std::clamp(num(0, 97.0f), kMinExpanded, 2000.0f);
            if (expanded) setExpanded(true);
        }
        else if (sel == "expanded") setExpanded(num(0, 1.0f) != 0.0f);
        else if (sel == "dark") { setTheme(num(0, 1.0f) != 0.0f); clearThemeName(); }
        else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Routing");
        b.addCombo("Selection side", "side", side, {"in", "out"});
        if (!split) b.addInt("Outputs / bus channels", "outs", outs, 1, side == SideOut ? kMaxChan : kMaxOut);

        b.section("Selection");
        b.addInt("First channel", "first", first, 0, kMaxChan - 1);
        b.addInt("Channels", "count", count, 1, kMaxChan);
        b.addBool("All channels", "all", all);
        b.addInt("Step (0 = channels)", "step", step, 0, kMaxChan);
        b.addBool("Wrap around", "wrap", wrap);

        b.section("Mix");
        b.addCombo("Mode", "mode", mix ? 1 : 0, {"direct", "mix"});
        b.addCombo("Mix level", "norm", norm, {"power", "avg", "none"});
        b.addFloat("Gain", "gain", gain, 0.0f, 1000.0f);
        b.addBool("Mute", "mute", mute);
        b.addFloat("Fade (ms)", "ramp", ramp_ms, 0.0f, 10000.0f);

        b.section("View");
        b.addBool("Expanded", "expanded", expanded);
        b.addInt("Expanded height", "expandheight", static_cast<int>(expanded_height), static_cast<int>(kMinExpanded), 2000);
        b.addCombo("Display", "view", view, {"numbers", "vu", "wave"});
        b.addFloat("Wave time (s)", "window", window_s, 0.1f, 60.0f);
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    // ------------------------------------------------------------------ presets & keep
    void saveStrips(StateWriter& w) {
        for (int c = 0; c < kMaxChan; ++c) {
            const size_t k = static_cast<size_t>(c);
            if (std::abs(ch_gain[k] - 1.0f) > 1e-4f) w.msg("chgain", {static_cast<float>(c), ch_gain[k]});
            if (ch_mute[k]) w.msg("chmute", {static_cast<float>(c), 1.0f});
            if (ch_solo[k]) w.msg("solo", {static_cast<float>(c), 1.0f});
        }
    }

    void saveState(StateWriter& w) { saveStrips(w); }

    void savePreset(StateWriter& w) {
        w.msg("reset", {});
        w.msg("side", Atoms().s(side == SideOut ? "out" : "in"));
        if (!split) w.msg("outs", {static_cast<float>(outs)});
        w.msg("all", {all ? 1.0f : 0.0f});
        w.msg("first", {static_cast<float>(first)});
        w.msg("count", {static_cast<float>(count)});
        w.msg("mode", Atoms().s(mix ? "mix" : "direct"));
        w.msg("gain", {gain});
        w.msg("mute", {mute ? 1.0f : 0.0f});
        saveStrips(w);
    }

    void applyPreset(const char* s, int argc, t_atom* argv) {
        if (std::string(s ? s : "") == "reset") clearStrips();
        else if (std::string(s ? s : "") == "chgain" && argc >= 2)
            setChGain(clampi(atom_getfloat(&argv[0]), 0, kMaxChan - 1), atom_getfloat(&argv[1]));
        else if (std::string(s ? s : "") == "chmute" && argc >= 2)
            setChMute(clampi(atom_getfloat(&argv[0]), 0, kMaxChan - 1), atom_getfloat(&argv[1]) != 0.0f);
        else if (std::string(s ? s : "") == "solo" && argc >= 2)
            setChSolo(clampi(atom_getfloat(&argv[0]), 0, kMaxChan - 1), atom_getfloat(&argv[1]) != 0.0f);
        else setParam(s, argc, argv);
    }

    void presetOutput() {
        emitState();
        emitOne("mute", mute ? 1.0f : 0.0f);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string m = method;
        if (argc >= 1 && !restoringState() &&
            ((m == "first" && atom_getfloat(argv) == static_cast<float>(first)) ||
             (m == "count" && atom_getfloat(argv) == static_cast<float>(count))))
            return;
        setParam(method, argc, argv);
    }

private:
    static int clampi(float v, int lo, int hi) {
        if (!(v > static_cast<float>(lo))) return lo;
        return v >= static_cast<float>(hi) ? hi : static_cast<int>(v);
    }

    int ctrlOutlet() const { return hdr.sigoutlets; }
    static float toDb(float lin) { return lin > 1e-9f ? 20.0f * std::log10(lin) : -200.0f; }

    void sizeLevels(int n) {
        hist.assign(static_cast<size_t>(n) * kCols, 0.0f);
        acc.assign(static_cast<size_t>(n), 0.0f);
        acc_n = 0;
        vu_peak.assign(static_cast<size_t>(n), 0.0f);
        vu_db.assign(static_cast<size_t>(n), -200.0f);
    }

    void resetLevels() {
        std::fill(hist.begin(), hist.end(), 0.0f);
        std::fill(acc.begin(), acc.end(), 0.0f);
        std::fill(vu_peak.begin(), vu_peak.end(), 0.0f);
        std::fill(vu_db.begin(), vu_db.end(), -200.0f);
        acc_n = 0;
    }

    bool updateMeters() {
        const float fall = kFallDbs * static_cast<float>(std::max(0.0, clock_gettimesince(vu_time))) / 1000.0f;
        vu_time = clock_getlogicaltime();
        bool moved = false;
        for (size_t i = 0; i < vu_db.size(); ++i) {
            float db = std::max(toDb(vu_peak[i]), vu_db[i] - fall);
            if (db < kFloorDb) db = -200.0f;
            moved = moved || std::fabs(db - vu_db[i]) > 0.1f;
            vu_db[i] = db;
            vu_peak[i] = 0.0f;
        }
        return moved;
    }

    void emitOne(const char* selector, float v) {
        t_atom a;
        SETFLOAT(&a, v);
        outletAnything(ctrlOutlet(), gensym(selector), 1, &a);
    }

    void emitState() {
        if (side == SideOut) {
            emitOne("sources", static_cast<float>(nsrc));
            emitOne("channels", static_cast<float>(outs));
        } else {
            emitOne("channels", static_cast<float>(nsrc));
        }
        emitOne("all", all ? 1.0f : 0.0f);
        emitOne("count", static_cast<float>(count));
        if (side == SideIn) emitOne("outs", static_cast<float>(split ? hdr.sigoutlets : outs));
        t_atom a;
        SETSYMBOL(&a, gensym(mix ? "mix" : "direct"));
        outletAnything(ctrlOutlet(), gensym("mode"), 1, &a);
        emitOne("first", static_cast<float>(first));
    }

    static void onInfoTick(GrBus* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->reported_nsrc = self->nsrc;
        self->emitOne(self->side == SideOut ? "sources" : "channels", static_cast<float>(self->nsrc));
    }

    static void onGuiTick(GrBus* self) {
        gramsci::StateLock lk(self->stateMutex());
        const uint64_t c = self->cols.load(std::memory_order_acquire);
        if (self->expanded && self->view == Vu) {
            if (self->updateMeters()) self->repaint(gramsci::LAYER_MAIN);
        } else if (self->expanded && self->view == Wave && c != self->drawn_cols &&
                   c <= self->last_sound.load(std::memory_order_relaxed) + kCols + 1) {
            self->drawn_cols = c;
            self->repaint(gramsci::LAYER_MAIN);
        }
        clock_delay(self->gui_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }
};

#if GR_BUS_KIND == 1
extern "C" void setup_gr0x2emco_tilde(void) {
    GrBus<kMco>::registerClass("gr.mco~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    class_sethelpsymbol(GrBus<kMco>::pdClass(), gensym("gr.bus~"));
}
extern "C" void setup_gr0x2emco0x7e(void) { setup_gr0x2emco_tilde(); }
#elif GR_BUS_KIND == 2
extern "C" void setup_gr0x2emci_tilde(void) {
    GrBus<kMci>::registerClass("gr.mci~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    class_sethelpsymbol(GrBus<kMci>::pdClass(), gensym("gr.bus~"));
}
extern "C" void setup_gr0x2emci0x7e(void) { setup_gr0x2emci_tilde(); }
#else
extern "C" void setup_gr0x2ebus_tilde(void) {
    GrBus<kBus>::registerClass("gr.bus~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
extern "C" void setup_gr0x2ebus0x7e(void) { setup_gr0x2ebus_tilde(); }
#endif
