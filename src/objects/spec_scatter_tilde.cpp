/**
 * @file spec_scatter_tilde.cpp
 * @brief gr.amb.spec.partials.delay~ (Ambisonics) and gr.spec.partials.delay~ (stereo) - spectral partials delay & scatterer.
 *
 * [gr.amb.spec.partials.delay~ <order>]   mono in (or a bus: its first channel, W, is used), (order+1)^2 channels out (one multichannel outlet), control outlet
 * [gr.spec.partials.delay~]               mono in, left and right out, control outlet
 *
 * Finds the sinusoidal peaks of the input (FFT, sigmund~-like, or a multi-resolution CQT), follows them as partial
 * tracks and resynthesizes each one as a sine that is chopped into grains and thrown to a direction of its own. The
 * macro `disint` goes from the chord intact at the home direction (0) to every partial scattered in time and space (1).
 *
 * Creation only: @maxdelay <ms> (alias @delay, default 10000): the memory of the partials, i.e. the longest a grain may
 *   come after the moment it happened, at disint 1 (a grain draws a new delay from 0 to maxdelay x disint every time it
 *   starts). It sizes the history, so it is fixed when the object is made; live, the delay is moved by disint
 *   (0..1 of maxdelay) or by desintms <ms> [ramp ms] (= disint ms/maxdelay).
 * Messages: mode fft|cqt, fft <size>, hop <ms>, partials <n>, range <dB>, fmin/fmax <Hz>, track <cents>, tuning <Hz>,
 *   start <deg>, crumble <0..1>, tilt <-1..1>, shape <-1..1>, depth <0..1>, rho <0..20>, jrho <0..20> (rho +- jrho), rhomin/rhomax <distance> (the jitter range, around the home rho; rhodn/rhoup are the offsets that are saved), dist 0|1, rolloff <dB>, grain <ms>, fade <ms>, glide <ms>, spread <deg>, drift <deg/s>, scatter random|pitch|orbit,
 *   azi/ele <deg>, home <azi> <ele> [<rho>], disint <0..1> [ms], desintms <ms> [ms], (float = disint with `time`), time <ms>, dry <dB>, gain <dB>,
 *   seed <n>, reshuffle [n] (new seed: the grains sounding end as planned, the next ones draw anew), ord <0..7> (Ambisonics only), morph <ms>, view 2d|3d|map, scheme hue|fifths|mono, reset, state, dump.
 * `morph`: a preset recall glides the numeric parameters (and disint) to the stored values over that time.
 * While they glide (and after a recall) the control outlet sends `<name> set <value>` for disint, desintms, crumble,
 * tilt, shape, depth, rho, rhomin, rhomax, grain, fade, glide, spread, drift, azi, ele, dry, gain, start, rolloff, partials,
 * range and fmax, so a [route] can move sliders and number boxes (their `set` is silent) along with the sound.
 * Outlet (control): state <order> <channels> <mode> <fft> <latency> <partials> <active> <disint>;
 *   dump -> partial <index> <Hz> <dB> <azimuth> <elevation> <sounding>.
 */

#include "gramsci.hpp"
#include "gr_specscatter.h"
#include "gr_ordbadge.h"
#include "gr_pitchcolor.h"
#include "gr_sphere.h"

#include <atomic>
#include <cstdio>

namespace sc = gramsci::specscatter;
namespace ob = gramsci::ordbadge;
namespace amb = gramsci::amb;
namespace pcol = gramsci::pitchcolor;
namespace sph = gramsci::sphere;

template <bool kAmb>
class GrSpecScatter : public gramsci::Object<GrSpecScatter<kAmb>> {
public:
    using Base = gramsci::Object<GrSpecScatter<kAmb>>;
    using Base::hdr;
    using Base::repaint;
    using Base::stateMutex;
    using Base::width;
    using Base::height;
    using Base::useTheme;
    using Base::createDspOutlets;
    using PropertyBuilder = typename Base::PropertyBuilder;
    using StateWriter = typename Base::StateWriter;
    using Atoms = typename Base::Atoms;

    static constexpr const char* kObj = kAmb ? "gr.amb.spec.partials.delay~" : "gr.spec.partials.delay~";
    static constexpr float kHeaderH = 17.0f;
    static constexpr float kHeight = 128.0f;
    static constexpr int kMaxOrd = 7;
    static constexpr bool keepsByDefault() { return true; }
    static constexpr bool followsDefaultTheme() { return true; }

    sc::Params pr;
    int mode = sc::kCqt;
    int fft = 8192;
    int ord = 3, ord_args = 3;
    unsigned reshuffle_n = 1u;
    float dis_tgt = 1.0f, dis_cur = 1.0f, dis_rate = 0.0f, time_ms = 0.0f;       // dis_rate: disint per sample
    bool expanded = true;
    int expanded_h = 0;
    ob::Menu menu;
    t_clock* gui_clock = nullptr;
    t_clock* info_clock = nullptr;

    bool dark = true;
    // display
    int view = 0;                                  // 0 circle (2d), 1 sphere (3d), 2 map
    int scheme = pcol::kHue;
    sph::Camera cam;
    gramsci::plane::Style st;
    bool orbiting = false;
    float press_x = 0.0f, press_y = 0.0f, yaw0 = 0.0f, pitch0 = 0.0f;
    // preset transitions: the numeric parameters glide to the stored values over `morph_ms`
    float maxdelay_ms = 10000.0f;  // fixed at creation (@maxdelay)
    float morph_ms = 0.0f;
    bool in_preset = false;
    bool was_moving = false;
    static constexpr int kNMorph = 16;
    static constexpr float sc::Params::* kMorph[kNMorph] = {
        &sc::Params::crumble, &sc::Params::tilt, &sc::Params::shape, &sc::Params::depth, &sc::Params::rho,
        &sc::Params::rho_dn, &sc::Params::rho_up, &sc::Params::grain_ms, &sc::Params::fade_ms, &sc::Params::glide_ms, &sc::Params::spread,
        &sc::Params::drift, &sc::Params::azi, &sc::Params::ele, &sc::Params::dry_db, &sc::Params::gain_db};
    float mv_tgt[kNMorph] = {};
    float mv_rate[kNMorph] = {};                   // change per sample, 0 = idle
    gramsci::Color c_bg, c_border, c_text, c_dim, c_accent, c_warn, c_header;

    double sr = 48000.0;
    int block = 64, nch_out = 2;
    t_sample* in_vec = nullptr;
    t_sample* out_vec[amb::kMaxChannels] = {};
    sc::Engine eng;

    ~GrSpecScatter() {
        if (gui_clock) clock_free(gui_clock);
        if (info_clock) clock_free(info_clock);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        st.theme(t);
        dark = t.dark();
        c_bg = t.well;
        c_border = t.border;
        c_text = t.text;
        c_dim = t.textDim;
        c_accent = t.led;
        c_warn = t.rec;
        c_header = t.surface;
    }

    // ------------------------------------------------------------------ setup
    static int fftChoice(float v) {
        int n = 1024;
        if (v < 16.0f) return 1024 << std::clamp(static_cast<int>(v), 0, 5);   // an index of the combo
        while (n < v && n < 32768) n <<= 1;
        return n;
    }

    void setup(const gramsci::ArgParser& p) {
        if (kAmb) ord = std::clamp(static_cast<int>(p.getFloat("ord order", p.getPositionalFloat(0, 3.0f))), 0, kMaxOrd);
        ord_args = ord;
        {
            const std::string m = p.getString("mode", "cqt");
            mode = m == "fft" ? sc::kFft : sc::kCqt;
        }
        fft = fftChoice(p.getFloat("fft", 8192.0f));
        pr.hop_ms = std::clamp(p.getFloat("hop", 20.0f), 5.0f, 200.0f);
        pr.npart = std::clamp(static_cast<int>(p.getFloat("partials", 48.0f)), 1, sc::kMaxTracks);
        pr.range_db = std::clamp(p.getFloat("range", 50.0f), 10.0f, 100.0f);
        pr.fmin = std::clamp(p.getFloat("fmin", 40.0f), 10.0f, 20000.0f);
        pr.fmax = std::clamp(p.getFloat("fmax", 12000.0f), pr.fmin, 20000.0f);
        pr.track_cents = std::clamp(p.getFloat("track", 50.0f), 5.0f, 400.0f);
        pr.a4 = std::clamp(p.getFloat("tuning", 442.0f), 400.0f, 480.0f);
        maxdelay_ms = std::clamp(p.getFloat("maxdelay delay", 10000.0f), 0.0f, sc::kMaxDelayMs);
        pr.start_deg = std::clamp(p.getFloat("start", -1.0f), -1.0f, 180.0f);
        pr.crumble = std::clamp(p.getFloat("crumble", 0.6f), 0.0f, 1.0f);
        pr.grain_ms = std::clamp(p.getFloat("grain", 120.0f), 10.0f, 10000.0f);
        pr.fade_ms = std::clamp(p.getFloat("fade", 20.0f), 1.0f, 2000.0f);
        pr.glide_ms = std::clamp(p.getFloat("glide", 80.0f), 1.0f, 10000.0f);
        pr.spread = std::clamp(p.getFloat("spread", 180.0f), 0.0f, 180.0f);
        pr.drift = std::clamp(p.getFloat("drift", 0.0f), 0.0f, 3600.0f);
        pr.tilt = std::clamp(p.getFloat("tilt", 0.0f), -1.0f, 1.0f);
        pr.rho = std::clamp(p.getFloat("rho", 1.0f), 0.0f, 20.0f);
        pr.rho_dn = pr.rho_up = std::clamp(p.getFloat("jrho", 0.0f), 0.0f, 20.0f);
        if (p.has("rhomin")) pr.rho_dn = std::max(0.0f, pr.rho - p.getFloat("rhomin", pr.rho));
        if (p.has("rhomax")) pr.rho_up = std::max(0.0f, p.getFloat("rhomax", pr.rho) - pr.rho);
        pr.dist = p.getBool("dist", true);
        pr.rolloff_db = std::clamp(p.getFloat("rolloff", 6.0f), 0.0f, 24.0f);
        pr.shape = std::clamp(p.getFloat("shape", 0.0f), -1.0f, 1.0f);
        pr.depth = std::clamp(p.getFloat("depth", 1.0f), 0.0f, 1.0f);
        {
            const std::string s = p.getString("scatter", "random");
            pr.scatter = s == "pitch" ? sc::kPitch : s == "orbit" ? sc::kOrbit : sc::kRandom;
        }
        morph_ms = std::clamp(p.getFloat("morph", 0.0f), 0.0f, 600000.0f);
        {
            const std::string v = p.getString("view", "2d");
            view = v == "3d" ? 1 : v == "map" ? 2 : 0;
            scheme = pcol::parse(p.getString("scheme", "hue"), pcol::kHue);
        }
        pr.azi = p.getFloat("azi", 0.0f);
        pr.ele = std::clamp(p.getFloat("ele", 0.0f), -90.0f, 90.0f);
        dis_tgt = dis_cur = std::clamp(p.getFloat("disint", 1.0f), 0.0f, 1.0f);
        time_ms = std::max(0.0f, p.getFloat("time", 0.0f));
        pr.dry_db = std::clamp(p.getFloat("dry", -120.0f), -120.0f, 12.0f);
        pr.gain_db = std::clamp(p.getFloat("gain", 0.0f), -60.0f, 24.0f);
        pr.seed = std::clamp(static_cast<int>(p.getFloat("seed", 12345.0f)), 1, 1000000);

        dark = p.getBool("dark", true) && !p.getBool("light", false);
        useTheme(p);
        createDspOutlets(kAmb ? 1 : 2, 1);
        hdr.inlets = 1;
        expanded = !p.getBool("collapsed", false);
        expanded_h = static_cast<int>(kHeight);
        this->setResizable(true, 260, static_cast<int>(kHeaderH), false);
        this->setSize(std::max(300.0f, p.getFloat("width w", 420.0f)), expanded ? p.getFloat("height h", kHeight) : kHeaderH);
        this->setGuiFps(20.0f);
        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrSpecScatter::onGuiTick));
        clock_delay(gui_clock, 50.0);
        info_clock = clock_new(this, reinterpret_cast<t_method>(&GrSpecScatter::onInfoTick));
    }

    // ------------------------------------------------------------------ DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0;
        block = sp[0]->s_n;
        in_vec = sp[0]->s_vec;
        if (kAmb) {
            nch_out = amb::channelsForOrder(ord);
            signal_setmultiout(&sp[1], nch_out);
            for (int c = 0; c < nch_out; ++c) out_vec[c] = sp[1]->s_vec + static_cast<size_t>(c) * static_cast<size_t>(block);
        } else {
            nch_out = 2;
            signal_setmultiout(&sp[1], 1);
            signal_setmultiout(&sp[2], 1);
            out_vec[0] = sp[1]->s_vec;
            out_vec[1] = sp[2]->s_vec;
        }
        eng.init(sr, kAmb ? ord : -1, fft, mode, pr.a4, maxdelay_ms);
        dsp_add(&GrSpecScatter::performCallback, 1, this);
        clock_delay(info_clock, 0.0);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrSpecScatter*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const int n = block;
        if (!in_vec || nch_out <= 0) return;
        // the macro glides to its target
        if (dis_cur != dis_tgt) {
            const float step = dis_rate > 0.0f ? dis_rate * static_cast<float>(n) : 1.0f;
            dis_cur += std::clamp(dis_tgt - dis_cur, -step, step);
        }
        for (int k = 0; k < kNMorph; ++k) {
            if (mv_rate[k] == 0.0f) continue;
            float& v = pr.*kMorph[k];
            const float d = mv_tgt[k] - v, step = mv_rate[k] * static_cast<float>(n);
            if (std::fabs(d) <= step) { v = mv_tgt[k]; mv_rate[k] = 0.0f; }
            else v += d > 0.0f ? step : -step;
        }
        sc::Params q = pr;
        q.disint = dis_cur;
        float* outs[amb::kMaxChannels];
        for (int off = 0; off < n; off += 2048) {
            const int m = std::min(2048, n - off);
            for (int c = 0; c < nch_out; ++c) outs[c] = out_vec[c] + off;
            eng.process(in_vec + off, outs, nch_out, m, q);
        }
    }

    // ------------------------------------------------------------------ messages
    void onFloat(int, float f) {
        setDisint(f, time_ms);
    }
    void onBang(int) { emitState(); }

    void setDisint(float v, float ms) {
        dis_tgt = std::clamp(v, 0.0f, 1.0f);
        // the ramp takes `ms` to reach the target, whatever the distance
        dis_rate = ms > 0.0f ? static_cast<float>(std::fabs(dis_tgt - dis_cur) / (sr * 0.001 * ms)) : 0.0f;
        if (ms <= 0.0f) dis_cur = dis_tgt;
        repaint(gramsci::LAYER_ALL);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "state") { emitState(); return; }
        if (sel == "dump") { dump(); return; }
        if (!setParam(sel, argc, argv)) pd_error(&hdr.pd, "[%s] unknown message: %s", kObj, sel.c_str());
        else if (!in_preset && (sel == "rho" || sel == "home" || sel == "jrho" || sel == "rhodn" || sel == "rhoup")) emitJitter();
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d, int i = 0) {
            return (argc > i && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d;
        };
        if (sel == "morph") { morph_ms = std::clamp(num(morph_ms), 0.0f, 600000.0f); return true; }
        if (sel == "view") {
            view = gramsci::choiceIndex(argc, argv, {"2d", "3d", "map"}, view);
            repaint(gramsci::LAYER_ALL);
            return true;
        }
        if (sel == "scheme") {
            scheme = gramsci::choiceIndex(argc, argv, {"hue", "fifths", "mono"}, scheme);
            repaint(gramsci::LAYER_ALL);
            return true;
        }
        if (in_preset && morph_ms > 0.0f && sel != "disint") {
            // run the message on a copy, keep the old values and glide to the new ones
            const sc::Params before = pr;
            in_preset = false;
            const bool ok = setParam(sel, argc, argv);
            in_preset = true;
            for (int k = 0; k < kNMorph; ++k) {
                const float now = pr.*kMorph[k], was = before.*kMorph[k];
                if (now == was) continue;
                mv_tgt[k] = now;
                mv_rate[k] = std::fabs(now - was) / static_cast<float>(sr * 0.001 * morph_ms);
                pr.*kMorph[k] = was;
            }
            return ok;
        }
        if (sel == "mode") {
            const int m = gramsci::choiceIndex(argc, argv, {"fft", "cqt"}, mode);
            if (m != mode) { mode = m; if (hdr.canvas) canvas_update_dsp(); }
        } else if (sel == "fft") {
            const int v = fftChoice(num(static_cast<float>(fft)));
            if (v != fft) { fft = v; if (hdr.canvas) canvas_update_dsp(); }
        } else if (sel == "tuning") {
            const float v = std::clamp(num(pr.a4), 400.0f, 480.0f);
            if (v != pr.a4) { pr.a4 = v; if (hdr.canvas) canvas_update_dsp(); }
        }
        else if (sel == "hop") pr.hop_ms = std::clamp(num(pr.hop_ms), 5.0f, 200.0f);
        else if (sel == "partials") pr.npart = std::clamp(static_cast<int>(num(static_cast<float>(pr.npart))), 1, sc::kMaxTracks);
        else if (sel == "range") pr.range_db = std::clamp(num(pr.range_db), 10.0f, 100.0f);
        else if (sel == "fmin") pr.fmin = std::clamp(num(pr.fmin), 10.0f, pr.fmax);
        else if (sel == "fmax") pr.fmax = std::clamp(num(pr.fmax), pr.fmin, 20000.0f);
        else if (sel == "track") pr.track_cents = std::clamp(num(pr.track_cents), 5.0f, 400.0f);
        else if (sel == "delay" || sel == "maxdelay") {
            pd_error(&hdr.pd, "[%s] maxdelay is set when the object is created (@maxdelay <ms>, now %g); to move the delay use disint or desintms <ms>", kObj, static_cast<double>(maxdelay_ms));
            return true;
        }
        else if (sel == "start") pr.start_deg = std::clamp(num(pr.start_deg), -1.0f, 180.0f);
        else if (sel == "crumble") pr.crumble = std::clamp(num(pr.crumble), 0.0f, 1.0f);
        else if (sel == "grain") pr.grain_ms = std::clamp(num(pr.grain_ms), 10.0f, 10000.0f);
        else if (sel == "fade") pr.fade_ms = std::clamp(num(pr.fade_ms), 1.0f, 2000.0f);
        else if (sel == "glide") pr.glide_ms = std::clamp(num(pr.glide_ms), 1.0f, 10000.0f);
        else if (sel == "spread") pr.spread = std::clamp(num(pr.spread), 0.0f, 180.0f);
        else if (sel == "drift") pr.drift = std::clamp(num(pr.drift), 0.0f, 3600.0f);
        else if (sel == "tilt") pr.tilt = std::clamp(num(pr.tilt), -1.0f, 1.0f);
        else if (sel == "rho" || sel == "distance") pr.rho = std::clamp(num(pr.rho), 0.0f, 20.0f);
        else if (sel == "jrho") pr.rho_dn = pr.rho_up = std::clamp(num(pr.rho_dn), 0.0f, 20.0f);      // symmetric: rho +- jrho
        else if (sel == "rhodn") pr.rho_dn = std::clamp(num(pr.rho_dn), 0.0f, 20.0f);              // offsets from the home distance
        else if (sel == "rhoup") pr.rho_up = std::clamp(num(pr.rho_up), 0.0f, 20.0f);
        else if (sel == "rhomin") pr.rho_dn = std::clamp(pr.rho - num(pr.rho - pr.rho_dn), 0.0f, 20.0f);  // absolute distances
        else if (sel == "rhomax") pr.rho_up = std::clamp(num(pr.rho + pr.rho_up) - pr.rho, 0.0f, 20.0f);
        else if (sel == "dist") pr.dist = argc > 0 ? num(1.0f) != 0.0f : true;
        else if (sel == "rolloff") pr.rolloff_db = std::clamp(num(pr.rolloff_db), 0.0f, 24.0f);
        else if (sel == "shape") pr.shape = std::clamp(num(pr.shape), -1.0f, 1.0f);
        else if (sel == "depth") pr.depth = std::clamp(num(pr.depth), 0.0f, 1.0f);
        else if (sel == "scatter") pr.scatter = gramsci::choiceIndex(argc, argv, {"random", "pitch", "orbit"}, pr.scatter);
        else if (sel == "azi") pr.azi = num(pr.azi);
        else if (sel == "ele") pr.ele = std::clamp(num(pr.ele), -90.0f, 90.0f);
        else if (sel == "home") {
            pr.azi = num(pr.azi, 0);
            pr.ele = std::clamp(num(pr.ele, 1), -90.0f, 90.0f);
            if (argc > 2) pr.rho = std::clamp(num(pr.rho, 2), 0.0f, 20.0f);
        }
        else if (sel == "disint") setDisint(num(dis_tgt), argc > 1 ? num(0.0f, 1) : (in_preset ? morph_ms : time_ms));
        else if (sel == "desintms") setDisint(maxdelay_ms > 0.5f ? num(0.0f) / maxdelay_ms : 0.0f, argc > 1 ? num(0.0f, 1) : (in_preset ? morph_ms : time_ms));
        else if (sel == "reshuffle") {
            // new random sequence: the grains sounding end as planned, the next ones draw delay and direction anew
            reshuffle_n = reshuffle_n * 1103515245u + 12345u + static_cast<unsigned>(pr.seed);
            pr.seed = 1 + static_cast<int>((argc > 0 ? static_cast<unsigned>(std::max(1.0f, num(1.0f))) : (reshuffle_n >> 8)) % 1000000u);
        }
        else if (sel == "time") time_ms = std::max(0.0f, num(time_ms));
        else if (sel == "dry") pr.dry_db = std::clamp(num(pr.dry_db), -120.0f, 12.0f);
        else if (sel == "gain") pr.gain_db = std::clamp(num(pr.gain_db), -60.0f, 24.0f);
        else if (sel == "seed") pr.seed = std::clamp(static_cast<int>(num(static_cast<float>(pr.seed))), 1, 1000000);
        else if (sel == "ord" || sel == "order") {
            if (!kAmb) return false;
            setOrder(std::clamp(static_cast<int>(num(static_cast<float>(ord))), 0, kMaxOrd));
            return true;
        }
        else if (sel == "reset") eng.reset();
        else if (sel == "dark") { dark = num(1.0f) != 0.0f; this->clearThemeName(); }
        else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    void setOrder(int o) {
        if (o == ord) return;
        ord = o;
        if (hdr.canvas) canvas_update_dsp();
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ order badge (Ambisonics only)
    std::string badgeText() const { return ob::text(ord, false, 0, amb::channelsForOrder(ord)); }
    ob::Colors badgeColors() const { return {c_header, c_bg, c_border, c_text, c_accent, c_warn}; }
    ob::Box badgeAt(float W) const { return ob::badgeBox(*this, W - 22.0f, kHeaderH, badgeText()); }

    void setExpanded(bool exp) {
        if (expanded == exp) return;
        if (!exp) expanded_h = std::max(height(), static_cast<int>(kHeight));
        expanded = exp;
        if (!exp) menu = {};
        this->setSize(width(), exp ? std::max(expanded_h, static_cast<int>(kHeight)) : static_cast<int>(kHeaderH));
        repaint(gramsci::LAYER_ALL);
    }
    void onResized(int, int h) {
        if (expanded && h > static_cast<int>(kHeaderH) + 8) expanded_h = h;
        repaint(gramsci::LAYER_ALL);
    }
    void openMenu(bool open) { menu.open = open; menu.hover = ob::kNone; repaint(gramsci::LAYER_ALL); }
    void pressMenu(float x, float y) {
        const int code = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), kHeaderH, false, x, y);
        openMenu(false);
        if (code >= 0 && code <= kMaxOrd) setOrder(code);
    }
    void mouseMoved(float x, float y, int) {
        if (!menu.open) return;
        const int c = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), kHeaderH, false, x, y);
        if (c != menu.hover) { menu.hover = c; repaint(gramsci::LAYER_MAIN); }
    }
    // plot area and the three view chips at its top right
    struct Area { float x, y, w, h; };
    Area plotArea() const {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float py = kHeaderH + 20.0f;
        return {8.0f, py, W - 16.0f, H - py - 8.0f};
    }
    int chipAt(float x, float y) const {
        const Area a = plotArea();
        const float cw = 26.0f, chh = 12.0f, x0 = a.x + a.w - 3.0f * cw - 4.0f, y0 = a.y + 3.0f;
        if (y < y0 || y > y0 + chh || x < x0 || x > x0 + 3.0f * cw) return -1;
        return static_cast<int>((x - x0) / cw);
    }
    void mousePressed(float x, float y, int, int) {
        if (menu.open) { pressMenu(x, y); return; }
        const float W = static_cast<float>(width());
        if (y < kHeaderH) {
            if (!expanded || x >= W - 20.0f) { setExpanded(!expanded); return; }
            if (kAmb && badgeAt(W).contains(x, y)) openMenu(true);
            return;
        }
        const int c = chipAt(x, y);
        if (c >= 0) { view = c; repaint(gramsci::LAYER_ALL); return; }
        if (view == 1 && expanded) {
            const Area a = plotArea();
            if (x >= a.x && x <= a.x + a.w && y >= a.y && y <= a.y + a.h) {
                orbiting = true; press_x = x; press_y = y; yaw0 = cam.yaw; pitch0 = cam.pitch;
            }
        }
    }
    void mouseDragged(float x, float y, float, float, int) {
        if (!orbiting) return;
        cam.orbitDelta(x - press_x, y - press_y, yaw0, pitch0);
        repaint(gramsci::LAYER_MAIN);
    }
    void mouseReleased(float, float, int) { orbiting = false; }

    void saveLayout(StateWriter& w) {
        if (kAmb && ord != ord_args) w.msg("ord", {static_cast<float>(ord)});
    }
    bool savesProperty(const std::string& m) const { return m != "ordindex" && m != "desintms"; }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("Analysis");
        b.addCombo("Mode", "mode", mode, {"fft (sigmund-like)", "cqt (multi-resolution)"});
        b.addCombo("Window (largest)", "fft", fft == 32768 ? 5 : fft == 16384 ? 4 : fft == 8192 ? 3 : fft == 4096 ? 2 : fft == 2048 ? 1 : 0,
                   {"1024", "2048", "4096", "8192", "16384", "32768"});
        b.addFloat("Hop (ms)", "hop", pr.hop_ms, 5.0f, 200.0f);
        b.addInt("Partials (max)", "partials", pr.npart, 1, sc::kMaxTracks);
        b.addFloat("Range under the strongest (dB)", "range", pr.range_db, 10.0f, 100.0f);
        b.addFloat("Lowest partial (Hz)", "fmin", pr.fmin, 10.0f, 20000.0f);
        b.addFloat("Highest partial (Hz)", "fmax", pr.fmax, 10.0f, 20000.0f);
        b.addFloat("Track tolerance (cents)", "track", pr.track_cents, 5.0f, 400.0f);
        b.addFloat("Tuning A4 (Hz)", "tuning", pr.a4, 400.0f, 480.0f);
        b.section("Disintegration");
        b.addFloat("Disintegration (0-1)", "disint", dis_tgt, 0.0f, 1.0f);
        b.addFloat("Ramp time (ms)", "time", time_ms, 0.0f, 600000.0f);
        b.addFloat("Disintegration as max delay (ms)", "desintms", dis_tgt * maxdelay_ms, 0.0f, std::max(1.0f, maxdelay_ms));
        b.addFloat("Spectral tilt (-1 lows .. 1 highs first)", "tilt", pr.tilt, -1.0f, 1.0f);
        b.addFloat("Grain shape (-1 reverse perc. .. 0 hann .. 1 perc.)", "shape", pr.shape, -1.0f, 1.0f);
        b.addFloat("Shape depth (0-1)", "depth", pr.depth, 0.0f, 1.0f);
        b.addFloat("Crumble (silent fraction)", "crumble", pr.crumble, 0.0f, 1.0f);
        b.addFloat("Grain (ms)", "grain", pr.grain_ms, 10.0f, 10000.0f);
        b.addFloat("Fade (ms)", "fade", pr.fade_ms, 1.0f, 2000.0f);
        b.section("Space");
        b.addCombo("Scatter", "scatter", pr.scatter, {"random", "pitch", "orbit"});
        b.addFloat("Home azimuth (deg)", "azi", pr.azi, -180.0f, 180.0f);
        b.addFloat("Home elevation (deg)", "ele", pr.ele, -90.0f, 90.0f);
        b.addFloat("Start radius (deg, -1: at the arrival)", "start", pr.start_deg, -1.0f, 180.0f);
        b.addFloat("Spread = arrival radius (deg)", "spread", pr.spread, 0.0f, 180.0f);
        b.addFloat("Home distance rho", "rho", pr.rho, 0.0f, 20.0f);
        b.addFloat("Distance jitter below home (rho - this)", "rhodn", pr.rho_dn, 0.0f, 20.0f);
        b.addFloat("Distance jitter above home (rho + this)", "rhoup", pr.rho_up, 0.0f, 20.0f);
        b.addBool("Distance cues", "dist", pr.dist);
        b.addFloat("Rolloff (dB per doubling)", "rolloff", pr.rolloff_db, 0.0f, 24.0f);
        b.addFloat("Drift (deg/s)", "drift", pr.drift, 0.0f, 3600.0f);
        b.addFloat("Glide (ms)", "glide", pr.glide_ms, 1.0f, 10000.0f);
        b.section("Output");
        b.addFloat("Dry input (dB, -120 = off)", "dry", pr.dry_db, -120.0f, 12.0f);
        b.addFloat("Gain (dB)", "gain", pr.gain_db, -60.0f, 24.0f);
        if (kAmb) b.addInt("Ambisonics order", "ordindex", ord, 0, kMaxOrd);
        b.addInt("Seed", "seed", pr.seed, 1, 1000000);
        b.addFloat("Preset morph time (ms)", "morph", morph_ms, 0.0f, 600000.0f);
        b.section("Appearance");
        b.addCombo("View", "view", view, {"circle (2d)", "sphere (3d)", "map"});
        b.addCombo("Pitch colors", "scheme", scheme, {"hue (chromatic)", "hue (fifths)", "none"});
        this->themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    void onPropertyChange(const char* /*name*/, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (std::string(method) == "ordindex") {
            setOrder(std::clamp(static_cast<int>(atom_getfloat(argv)), 0, kMaxOrd));
            return;
        }
        setParam(method, argc, argv);
    }

    void savePreset(StateWriter& w) {
        w.msg("mode", Atoms().s(mode == sc::kFft ? "fft" : "cqt"));
        w.msg("scatter", Atoms().s(pr.scatter == sc::kPitch ? "pitch" : pr.scatter == sc::kOrbit ? "orbit" : "random"));
        w.msg("start", {pr.start_deg}); w.msg("crumble", {pr.crumble}); w.msg("tilt", {pr.tilt}); w.msg("shape", {pr.shape}); w.msg("depth", {pr.depth});
        w.msg("rho", {pr.rho}); w.msg("rhodn", {pr.rho_dn}); w.msg("rhoup", {pr.rho_up}); w.msg("grain", {pr.grain_ms}); w.msg("fade", {pr.fade_ms});
        w.msg("glide", {pr.glide_ms}); w.msg("spread", {pr.spread}); w.msg("drift", {pr.drift});
        w.msg("home", {pr.azi, pr.ele});
        w.msg("disint", {dis_tgt});
        w.msg("dry", {pr.dry_db}); w.msg("gain", {pr.gain_db});
    }
    void presetBegin() { in_preset = true; }
    void presetEnd() { in_preset = false; }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s ? s : "", argc, argv); }
    void presetOutput() { emitState(); emitParams(); }

    // ------------------------------------------------------------------ output
    int ctrlOutlet() const { return hdr.sigoutlets; }

    void emitState() {
        t_atom a[8];
        SETFLOAT(&a[0], static_cast<float>(kAmb ? ord : -1));
        SETFLOAT(&a[1], static_cast<float>(nch_out));
        SETSYMBOL(&a[2], gensym(mode == sc::kFft ? "fft" : "cqt"));
        SETFLOAT(&a[3], static_cast<float>(fft));
        SETFLOAT(&a[4], static_cast<float>(eng.latency()));
        SETFLOAT(&a[5], static_cast<float>(eng.alive()));
        SETFLOAT(&a[6], static_cast<float>(eng.active()));
        SETFLOAT(&a[7], dis_cur);
        this->outletAnything(ctrlOutlet(), gensym("state"), 8, a);
    }

    // the values that move (or may have moved) with a preset or a ramp, as `<name> set <value>`: a [route <name> ...]
    // gives a slider or a number box a silent `set`, so the controls follow the glide
    void sendSet(const char* n, float v) {
        t_atom a[2];
        SETSYMBOL(&a[0], gensym("set"));
        SETFLOAT(&a[1], v);
        this->outletAnything(ctrlOutlet(), gensym(n), 2, a);
    }
    // the jitter range follows the home distance (its axis): tell the range slider where it is now
    void emitJitter() {
        sendSet("rhomin", std::max(0.0f, pr.rho - pr.rho_dn));
        sendSet("rhomax", pr.rho + pr.rho_up);
    }
    void emitParams() {
        auto one = [&](const char* n, float v) { sendSet(n, v); };
        one("disint", dis_cur);
        one("desintms", dis_cur * maxdelay_ms);
        one("crumble", pr.crumble); one("tilt", pr.tilt); one("shape", pr.shape); one("depth", pr.depth);
        one("rho", pr.rho); one("rhomin", std::max(0.0f, pr.rho - pr.rho_dn)); one("rhomax", pr.rho + pr.rho_up); one("grain", pr.grain_ms); one("fade", pr.fade_ms);
        one("glide", pr.glide_ms); one("spread", pr.spread); one("drift", pr.drift); one("azi", pr.azi);
        one("ele", pr.ele); one("dry", pr.dry_db); one("gain", pr.gain_db);
        one("start", pr.start_deg); one("rolloff", pr.rolloff_db); one("partials", static_cast<float>(pr.npart));
        one("range", pr.range_db); one("fmax", pr.fmax);
    }
    bool moving() const {
        if (dis_cur != dis_tgt) return true;
        for (int k = 0; k < kNMorph; ++k) if (mv_rate[k] != 0.0f) return true;
        return false;
    }

    // one line per partial that exists now (indices from 0), strongest first is not guaranteed
    void dump() {
        int k = 0;
        for (int i = 0; i < eng.slots(); ++i) {
            if (!eng.slotAlive(i)) continue;
            t_atom a[6];
            const float x = eng.slotX(i), y = eng.slotY(i), z = eng.slotZ(i);
            SETFLOAT(&a[0], static_cast<float>(k++));
            SETFLOAT(&a[1], eng.slotFreq(i));
            SETFLOAT(&a[2], 20.0f * std::log10(eng.slotAmp(i) + 1e-9f));
            SETFLOAT(&a[3], std::atan2(y, x) * amb::kRadToDeg);
            SETFLOAT(&a[4], std::asin(std::clamp(z, -1.0f, 1.0f)) * amb::kRadToDeg);
            SETFLOAT(&a[5], eng.slotOn(i) ? 1.0f : 0.0f);
            this->outletAnything(ctrlOutlet(), gensym("partial"), 6, a);
        }
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, kHeaderH - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, kHeaderH, W - 1.0f, kHeaderH, 1.0f);
        }
        const float cy_h = kHeaderH * 0.5f;
        this->drawObjectName(g, kObj, 8.0f, cy_h, 8.5f, c_text, c_header);
        if (kAmb) {
            const ob::Box bb = badgeAt(W);
            ob::drawBadge(*this, g, bb, badgeText(), false, menu.open, badgeColors());
        } else {
            g.setColor(c_dim);
            this->drawTextCY(g, "stereo", W - 70.0f, cy_h, 46.0f, 8.5f);
        }
        g.setColor(c_text.withAlpha(0.75f));
        const float cd = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy_h + cd, W - 11.0f, cy_h - cd, 1.4f);
        g.drawLine(W - 11.0f, cy_h - cd, W - 8.0f, cy_h + cd, 1.4f);
        if (!expanded) {
            g.setColor(c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
            return;
        }

        char buf[96];
        const float fs = 9.0f, ty = kHeaderH + 9.0f;
        g.setColor(c_dim);
        std::snprintf(buf, sizeof buf, "%s %d  %d partials  %d sounding", mode == sc::kFft ? "fft" : "cqt", fft, eng.alive(), eng.active());
        this->drawTextCY(g, buf, 8.0f, ty, W * 0.6f, fs);
        g.setColor(c_accent);
        std::snprintf(buf, sizeof buf, "disint %.2f", static_cast<double>(dis_cur));
        this->drawTextCY(g, buf, W - 90.0f, ty, 82.0f, fs);

        drawPlot(g);
        if (kAmb && menu.open) ob::drawMenu(*this, g, W, H, kHeaderH, ob::selectedCode(ord, false), menu.hover, false, badgeColors());
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    // ------------------------------------------------------------------ plot of the partials
    struct Dot { float sx, sy, depth, r; gramsci::Color col; };

    gramsci::Color dotColor(int i, float alpha) const {
        return pcol::color(eng.slotFreq(i), pr.a4, scheme, dark, alpha, c_accent);
    }
    static float dotRadius(float lv) { return 1.8f + 4.2f * std::sqrt(std::min(1.0f, lv)); }
    float homeR() const { return pr.dist ? std::min(pr.rho, 4.0f) : 1.0f; }
    float slotDist(int i) const { return pr.dist ? std::min(eng.slotRho(i), 4.0f) : 1.0f; }

    void fillDot(gramsci::Graphics& g, const Dot& d) const {
        g.setColor(d.col.withAlpha(0.18f * static_cast<float>(d.col.a) / 255.0f));
        g.fillEllipse(d.sx - d.r * 1.9f, d.sy - d.r * 1.9f, d.r * 3.8f, d.r * 3.8f);
        g.setColor(d.col);
        g.fillEllipse(d.sx - d.r, d.sy - d.r, 2.0f * d.r, 2.0f * d.r);
    }

    void drawPlot(gramsci::Graphics& g) {
        const Area a = plotArea();
        if (a.w <= 20.0f || a.h <= 12.0f) return;
        g.setColor(c_border.withAlpha(0.35f));
        g.fillRoundedRect(a.x, a.y, a.w, a.h, 3.0f);
        const float side = std::min(a.w, a.h);
        const float cx = a.x + a.w * 0.5f, cy = a.y + a.h * 0.5f;
        const float ext = 1.25f;
        if (view == 2) {
            drawMap(g, a);
        } else if (view == 1) {
            sph::SphereGeom sg{cx, cy, side * 0.46f, ext};
            sph::drawSphereGrid(g, cam, sg, st, false);
            sph::drawListenerHead(g, cam, sg, st);
            std::vector<Dot> dots;
            dots.reserve(static_cast<size_t>(eng.slots()));
            for (int i = 0; i < eng.slots(); ++i) {
                const float lv = eng.slotLevel(i);
                if (lv < 0.01f) continue;
                const float r = slotDist(i);
                const sph::Proj p = cam.project(-eng.slotY(i) * r, eng.slotX(i) * r, eng.slotZ(i) * r, sg.cx, sg.cy, sg.unitR, sg.extent);
                dots.push_back({p.sx, p.sy, p.depth, dotRadius(lv) * (0.75f + 0.5f * p.depth),
                                dotColor(i, (0.3f + 0.7f * std::min(1.0f, lv)) * (0.45f + 0.55f * p.depth))});
            }
            std::sort(dots.begin(), dots.end(), [](const Dot& l, const Dot& r2) { return l.depth < r2.depth; });
            for (const Dot& d : dots) fillDot(g, d);
            sph::drawSphereGrid(g, cam, sg, st, true);
            sph::drawCardinalLabels(*this, g, cam, sg, st);
            const float ca = std::cos(pr.ele * amb::kDegToRad), hr = homeR();
            const sph::Proj h = cam.project(-ca * std::sin(pr.azi * amb::kDegToRad) * hr, ca * std::cos(pr.azi * amb::kDegToRad) * hr,
                                            std::sin(pr.ele * amb::kDegToRad) * hr, sg.cx, sg.cy, sg.unitR, sg.extent);
            g.setColor(c_warn.withAlpha(0.85f));
            g.strokeRect(h.sx - 3.0f, h.sy - 3.0f, 6.0f, 6.0f, 1.0f);
        } else {
            const float R = side * 0.46f, sc2 = R / ext;
            g.setColor(c_border.withAlpha(0.7f));
            g.strokeEllipse(cx - R, cy - R, 2.0f * R, 2.0f * R, 1.0f);
            g.setColor(c_text.withAlpha(0.4f));
            g.strokeEllipse(cx - sc2, cy - sc2, 2.0f * sc2, 2.0f * sc2, 1.0f);
            g.setColor(c_border.withAlpha(0.7f));
            g.drawLine(cx - R, cy, cx + R, cy, 1.0f);
            g.drawLine(cx, cy - R, cx, cy + R, 1.0f);
            g.setColor(c_text.withAlpha(0.6f));
            this->drawTextCY(g, "F", cx + 3.0f, cy - R + 5.0f, 10.0f, 7.5f);
            g.setColor(c_text.withAlpha(0.7f));
            g.drawLine(cx - 3.0f, cy + 3.0f, cx, cy - 4.0f, 1.2f);
            g.drawLine(cx, cy - 4.0f, cx + 3.0f, cy + 3.0f, 1.2f);
            for (int i = 0; i < eng.slots(); ++i) {
                const float lv = eng.slotLevel(i);
                if (lv < 0.01f) continue;
                const float hz = std::hypot(eng.slotX(i), eng.slotY(i));
                // azimuth only: front is up, left is to the left
                const float ux = hz > 1e-4f ? -eng.slotY(i) / hz : 0.0f, uy = hz > 1e-4f ? eng.slotX(i) / hz : 0.0f;
                const float r = std::min(slotDist(i), ext) * sc2;
                fillDot(g, {cx + ux * r, cy - uy * r, 1.0f, dotRadius(lv), dotColor(i, 0.3f + 0.7f * std::min(1.0f, lv))});
            }
            const float hr = std::min(homeR(), ext) * sc2;
            g.setColor(c_warn.withAlpha(0.85f));
            g.strokeRect(cx - std::sin(pr.azi * amb::kDegToRad) * hr - 3.0f, cy - std::cos(pr.azi * amb::kDegToRad) * hr - 3.0f, 6.0f, 6.0f, 1.0f);
        }
        drawChips(g, a);
        drawPitchStrip(g, a);
    }

    // azimuth (left to right = left to right in the room) by elevation
    void drawMap(gramsci::Graphics& g, const Area& a) {
        g.setColor(c_border.withAlpha(0.7f));
        g.drawLine(a.x + a.w * 0.5f, a.y, a.x + a.w * 0.5f, a.y + a.h, 1.0f);
        g.drawLine(a.x, a.y + a.h * 0.5f, a.x + a.w, a.y + a.h * 0.5f, 1.0f);
        for (int i = 0; i < eng.slots(); ++i) {
            const float lv = eng.slotLevel(i);
            if (lv < 0.01f) continue;
            const float az = std::atan2(eng.slotY(i), eng.slotX(i)) * amb::kRadToDeg;
            const float el = std::asin(std::clamp(eng.slotZ(i), -1.0f, 1.0f)) * amb::kRadToDeg;
            fillDot(g, {a.x + a.w * (0.5f - az / 360.0f), a.y + a.h * (0.5f - el / 180.0f), 1.0f, dotRadius(lv),
                        dotColor(i, 0.3f + 0.7f * std::min(1.0f, lv))});
        }
        g.setColor(c_warn.withAlpha(0.85f));
        g.strokeRect(a.x + a.w * (0.5f - pr.azi / 360.0f) - 3.0f, a.y + a.h * (0.5f - pr.ele / 180.0f) - 3.0f, 6.0f, 6.0f, 1.0f);
    }

    void drawChips(gramsci::Graphics& g, const Area& a) {
        static const char* names[3] = {"2d", "3d", "map"};
        const float cw = 26.0f, chh = 12.0f, x0 = a.x + a.w - 3.0f * cw - 4.0f, y0 = a.y + 3.0f;
        for (int k = 0; k < 3; ++k) {
            const bool on = k == view;
            g.setColor(on ? c_accent.withAlpha(0.9f) : c_header.withAlpha(0.8f));
            g.fillRoundedRect(x0 + static_cast<float>(k) * cw, y0, cw - 2.0f, chh, 3.0f);
            g.setColor(on ? gramsci::theme::contrastInk(c_accent) : c_dim);
            this->drawTextCY(g, names[k], x0 + static_cast<float>(k) * cw + 5.0f, y0 + chh * 0.5f, cw - 6.0f, 7.5f);
        }
    }

    // the twelve pitch classes (C to B) in the current scheme, bottom left of the plot
    void drawPitchStrip(gramsci::Graphics& g, const Area& a) {
        if (scheme == pcol::kMono || a.h < 50.0f) return;
        const float x0 = a.x + 4.0f, y0 = a.y + a.h - 8.0f, w = 5.0f;
        for (int k = 0; k < 12; ++k) {
            const float hz = pr.a4 * std::pow(2.0f, (static_cast<float>(k) - 9.0f) / 12.0f);
            g.setColor(pcol::color(hz, pr.a4, scheme, dark));
            g.fillRect(x0 + static_cast<float>(k) * w, y0, w - 0.5f, 4.0f);
        }
        g.setColor(c_dim);
        this->drawTextCY(g, "C", x0, y0 - 5.0f, 8.0f, 6.5f);
    }

    static void onGuiTick(GrSpecScatter* self) {
        if (self->expanded) self->repaint(gramsci::LAYER_MAIN);
        const bool mv = self->moving();
        if (mv || self->was_moving) {
            gramsci::StateLock lk(self->stateMutex());
            self->emitParams();
        }
        self->was_moving = mv;
        clock_delay(self->gui_clock, 66.0);
    }
    static void onInfoTick(GrSpecScatter* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->emitState();
        self->repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2espec0x2epartials0x2edelay_tilde(void) {
    GrSpecScatter<false>::registerClass("gr.spec.partials.delay~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
extern "C" void setup_gr0x2espec0x2epartials0x2edelay0x7e(void) { setup_gr0x2espec0x2epartials0x2edelay_tilde(); }

#ifdef GR_SPECSCATTER_AMB
extern "C" void setup_gr0x2eamb0x2espec0x2epartials0x2edelay_tilde(void) {
    GrSpecScatter<true>::registerClass("gr.amb.spec.partials.delay~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
extern "C" void setup_gr0x2eamb0x2espec0x2epartials0x2edelay0x7e(void) { setup_gr0x2eamb0x2espec0x2epartials0x2edelay_tilde(); }
#endif
