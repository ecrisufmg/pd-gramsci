/**
 * @file amb_mic_tilde.cpp
 * @brief gr.spat.amb.mic~ (alias gr.amb.mic~) - virtual microphones in an Ambisonics sound field (ACN, orders 0..8)
 *
 * One multichannel Ambisonics inlet, one multichannel outlet with one channel per microphone (or separate
 * outlets with @split) and a control outlet for info. Each microphone points to an azimuth and an elevation and
 * has a first order pattern a + (1 - a) cos(angle): a = 1 omnidirectional, 0.7 subcardioid, 0.5 cardioid,
 * 0.366 supercardioid, 0.25 hypercardioid, 0 figure of eight. Raising the pattern to a power `sharp` (1..8)
 * makes it narrower and uses that order of the field (a cardioid of order 3 has sharp 3). The gain on the axis is
 * always 1 and the sound field must be SN3D (ambiX) unless @format says otherwise.
 *
 * A direction change, a pattern change or a gain change take an optional time in ms (@ramp is the default); the
 * weights are faded within each block, so there are no clicks. With @scene the microphones follow the sources of
 * a scene (source n aims microphone n) and show up in gr.spat.3d and gr.spat.2d.
 *
 * Interface: a compact 26 px header bar showing microphone count, selected mic, pattern, sharp and array yaw,
 * with an expand toggle. Expanded, it draws a polar plot of all microphones' directional lobes (positive and
 * negative-phase lobes distinguished); click to select, drag to aim, Shift+drag vertically for pattern,
 * Alt+drag vertically for elevation, double-click to cycle patterns.
 *
 * Attributes: @ord <auto|0..8> @format <ambix|n3d|maxn|fuma> @ramp <ms> @yaw <deg> @stereo <xy|ortf|blumlein|ms>
 *             @ring <n> @mics <n> @scene <name> @split @expanded @width @height @guifps @theme @keep @presetname.
 */

#include "gramsci.hpp"
#include "gr_amb.h"
#include "gr_ordbadge.h"
#include "gr_amb_xform.h"
#include "gr_scene.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

namespace amb = gramsci::amb;
namespace ob = gramsci::ordbadge;

const char* const kObj = "gr.amb.mic~";
constexpr int kMaxMics = 64;

struct PatternName { const char* name; double a; };
constexpr PatternName kPatterns[] = {
    {"omni", 1.0}, {"subcardioid", 0.7}, {"cardioid", 0.5},
    {"supercardioid", 0.366}, {"hypercardioid", 0.25}, {"figure8", 0.0}
};

struct Mic {
    amb::Ramp azi, elev, pat, gain;
    int sharp = 1;
    bool active = true;
    bool dirty = true;
    std::vector<float> w;
    Mic() {
        pat.set(0.5);
        gain.set(1.0);
        w.assign(amb::kMaxChannels, 0.0f);
    }
};

}  // namespace

class GrAmbMic : public gramsci::Object<GrAmbMic> {
public:
    static constexpr float kCompactH = 17.0f;
    static constexpr float kHeaderH = 17.0f;
    static constexpr float kMinExpanded = 110.0f;
    static constexpr float kMinWidth = 240.0f;

    // control & DSP state (mics is fixed-size so perform() never sees reallocation)
    std::array<Mic, kMaxMics> mics;
    int mic_count = 1;
    int selected_mic = 0;
    amb::Ramp yaw;
    int order_limit = 3;            // the order of the bus (-1 = follow the input)
    int ord_args = 3;
    int warned_sig = -1;
    ob::Menu menu;
    bool menu_opened = false;       // the menu expanded the object (it folds back when the menu closes)
    amb::Fmt fmt = amb::Fmt::AmbiX;
    double ramp_ms = 30.0;
    bool split_out = false;
    std::string scene_name;
    gramsci::scene::Client* scene = nullptr;

    double sr = 48000.0;
    int block = 0, nin = 0, order = 0, dsp_nout = 0;
    bool ready = false;
    const t_sample* in = nullptr;
    t_sample* out = nullptr;
    t_sample* outs[kMaxMics] = {};
    std::vector<float> scratch, acc, wnew;

    // lock-free display snapshots updated by DSP (or control when DSP is idle)
    std::atomic<float> disp_azi[kMaxMics];
    std::atomic<float> disp_elev[kMaxMics];
    std::atomic<float> disp_pat[kMaxMics];
    std::atomic<float> disp_gain[kMaxMics];
    std::atomic<int> disp_sharp[kMaxMics];
    std::atomic<bool> disp_active[kMaxMics];
    std::atomic<int> disp_count{1}, disp_eff_ord{-1};
    std::atomic<float> disp_yaw{0.0f};
    std::atomic<uint64_t> disp_seq{1};
    uint64_t last_seq = 0;

    // UI state
    bool expanded = false;
    float expanded_height = 196.0f;
    int expected_w = 0, expected_h = 0;
    bool dark = true;
    gramsci::Color c_bg, c_header, c_border, c_grid, c_text, c_dim, c_accent, c_graph, c_ok, c_warn, c_sel;
    t_clock* gui_clock = nullptr;

    enum DragKind { DragNone = 0, DragPat, DragSharp, DragYaw, DragPolar };
    int drag_kind = DragNone;
    float drag_x0 = 0.0f, drag_y0 = 0.0f;
    double drag_v0 = 0.0;
    bool drag_moved = false;

    ~GrAmbMic() {
        stopRenderWorker();
        if (gui_clock) clock_free(gui_clock);
        delete scene;
        scene = nullptr;
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;
        c_header = t.surface;
        c_border = t.border;
        c_grid = t.grid;
        c_text = t.text;
        c_dim = t.textDim;
        c_accent = t.accent;
        c_graph = t.graph;
        c_ok = t.vu;
        c_warn = t.rec;
        c_sel = t.led;
    }

    // ---------------------------------------------------------------- setup
    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
        amb::tables();
        for (int i = 0; i < kMaxMics; ++i) {
            disp_azi[i].store(0.0f, std::memory_order_relaxed);
            disp_elev[i].store(0.0f, std::memory_order_relaxed);
            disp_pat[i].store(0.5f, std::memory_order_relaxed);
            disp_gain[i].store(1.0f, std::memory_order_relaxed);
            disp_sharp[i].store(1, std::memory_order_relaxed);
            disp_active[i].store(true, std::memory_order_relaxed);
        }

        split_out = p.getBool("split", false);
        scene_name = p.getText("scene", "");
        ramp_ms = std::max(0.0f, p.getFloat("ramp", 30.0f));
        yaw.set(p.getFloat("yaw", 0.0f));

        if (p.has("ord order")) {
            const auto ov = p.getValues("ord order");
            if (!ov.empty()) {
                if (ov[0].is_symbol && ov[0].s == "auto") order_limit = -1;
                else if (!ov[0].is_symbol) order_limit = std::clamp(static_cast<int>(ov[0].f), -1, amb::kMaxOrder);
            }
        }
        ord_args = order_limit;
        if (p.has("format norm")) {
            amb::Fmt f;
            if (amb::parseFmt(p.getString("format norm", "ambix"), f)) fmt = f;
        }

        if (p.positionalCount() > 0 && !p.positional()[0].is_symbol) {
            ringLayout(static_cast<int>(p.positional()[0].f), 0.5, 0.0, 0.0);
        }
        if (p.has("mics count")) {
            setCount(static_cast<int>(p.getFloat("mics count", 1.0f)));
        }
        auto dispatchAtoms = [&](const char* sel, const std::vector<gramsci::AtomValue>& vals) {
            if (vals.empty()) return;
            std::vector<t_atom> a(vals.size());
            for (size_t i = 0; i < vals.size(); ++i) {
                if (vals[i].is_symbol) SETSYMBOL(&a[i], gensym(vals[i].raw.c_str()));
                else SETFLOAT(&a[i], vals[i].f);
            }
            handle(sel, static_cast<int>(a.size()), a.data());
        };
        if (p.has("stereo")) dispatchAtoms("stereo", p.getValues("stereo"));
        if (p.has("ring")) dispatchAtoms("ring", p.getValues("ring"));

        for (int i = 0; i < mic_count; ++i) {
            for (amb::Ramp* r : {&mics[static_cast<size_t>(i)].azi, &mics[static_cast<size_t>(i)].elev,
                                 &mics[static_cast<size_t>(i)].pat, &mics[static_cast<size_t>(i)].gain})
                r->set(r->target);
        }
        yaw.set(yaw.target);

        expanded = p.getBool("expanded expand", false);
        const float w = std::max(kMinWidth, p.getFloat("width w", 384.0f));
        const float h = p.getFloat("height h", 196.0f);
        if (h >= kMinExpanded) expanded_height = h;
        setGuiFps(std::clamp(p.getFloat("guifps fps", 20.0f), 1.0f, 120.0f));

        useTheme(p);
        createDspOutlets(split_out ? mic_count : 1, 1);
        hdr.inlets = 1;
        setResizable(true, static_cast<int>(kMinWidth), static_cast<int>(kCompactH), false);
        sizeTo(w, expanded ? expanded_height : kCompactH);

        initScene();
        syncDisplayAtomics(0);
        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrAmbMic::onGuiTick));
        clock_delay(gui_clock, 1000.0 / static_cast<double>(guiFps()));
    }

    // ---------------------------------------------------------------- patterns & weights
    static bool parsePattern(const t_atom& a, double& out) {
        if (a.a_type == A_FLOAT) {
            out = std::clamp(static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a))), 0.0, 1.0);
            return true;
        }
        const std::string s = amb::atomText(a);
        for (const auto& p : kPatterns)
            if (s == p.name) { out = p.a; return true; }
        if (s == "omnidirectional") { out = 1.0; return true; }
        if (s == "sub" || s == "subcard") { out = 0.7; return true; }
        if (s == "card" || s == "cardioid") { out = 0.5; return true; }
        if (s == "super" || s == "supercard") { out = 0.366; return true; }
        if (s == "hyper" || s == "hypercard") { out = 0.25; return true; }
        if (s == "fig8" || s == "8" || s == "dipole" || s == "bidirectional" || s == "figure-8") { out = 0.0; return true; }
        return false;
    }

    static std::string patternText(double a, bool shortLabel = false) {
        for (const auto& p : kPatterns) {
            if (std::fabs(a - p.a) < 1e-6) {
                if (!shortLabel) return p.name;
                if (std::strcmp(p.name, "subcardioid") == 0) return "sub";
                if (std::strcmp(p.name, "cardioid") == 0) return "card";
                if (std::strcmp(p.name, "supercardioid") == 0) return "super";
                if (std::strcmp(p.name, "hypercardioid") == 0) return "hyper";
                if (std::strcmp(p.name, "figure8") == 0) return "fig8";
                return p.name;
            }
        }
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.2f", a);
        return buf;
    }

    static void patternCoeffs(double a, int sharp, int upto, double* outCoeffs) {
        static std::vector<double> nodes, weights;
        if (nodes.empty()) amb::gaussLegendre(24, nodes, weights);
        for (int l = 0; l <= upto; ++l) {
            double s = 0.0;
            for (size_t k = 0; k < nodes.size(); ++k) {
                const double p = std::pow(a + (1.0 - a) * nodes[k], sharp);
                s += weights[k] * p * amb::legendreP(l, nodes[k]);
            }
            outCoeffs[l] = 0.5 * (2.0 * l + 1.0) * s;
        }
    }

    int effectiveOrder() const {
        int o = std::min({order, amb::fmtMaxOrder(fmt), amb::kMaxOrder});
        if (order_limit >= 0) o = std::min(o, order_limit);
        return std::max(0, o);
    }

    void computeWeights(const Mic& m, long ahead, std::vector<float>& w) const {
        if (static_cast<int>(w.size()) < nin) w.assign(static_cast<size_t>(nin), 0.0f);
        else std::fill(w.begin(), w.end(), 0.0f);
        const int N = effectiveOrder();
        const int sharp = std::clamp(m.sharp, 1, std::max(1, N));
        const int use = std::min(sharp, N);
        const double a = std::clamp(m.pat.at(ahead), 0.0, 1.0);
        const double g = m.active ? m.gain.at(ahead) : 0.0;
        double coef[amb::kMaxOrder + 1];
        patternCoeffs(a, sharp, use, coef);
        float x = 1, y = 0, z = 0;
        amb::sphericalToCartesian(static_cast<float>(m.azi.at(ahead) + yaw.at(ahead)), static_cast<float>(m.elev.at(ahead)), x, y, z);
        float Y[amb::kMaxChannels];
        amb::evalSN3D(use, x, y, z, Y);
        const int n = amb::channelsForOrder(use);
        for (int acn = 0; acn < n; ++acn) {
            const int c = amb::fmtAcnToChannel(fmt, acn);
            if (c < 0 || c >= nin) continue;
            const int l = amb::isqrtInt(acn);
            w[static_cast<size_t>(c)] = static_cast<float>(g * coef[l] * Y[acn] / amb::fmtFromSN3D(fmt, acn));
        }
    }

    bool changing(const Mic& m) const {
        return m.dirty || m.azi.active() || m.elev.active() || m.pat.active() || m.gain.active() || yaw.active();
    }

    void syncDisplayAtomics(long ahead) {
        disp_count.store(mic_count, std::memory_order_relaxed);
        disp_yaw.store(static_cast<float>(yaw.at(ahead)), std::memory_order_relaxed);
        for (int i = 0; i < mic_count; ++i) {
            const Mic& m = mics[static_cast<size_t>(i)];
            disp_azi[i].store(static_cast<float>(m.azi.at(ahead)), std::memory_order_relaxed);
            disp_elev[i].store(static_cast<float>(m.elev.at(ahead)), std::memory_order_relaxed);
            disp_pat[i].store(static_cast<float>(m.pat.at(ahead)), std::memory_order_relaxed);
            disp_gain[i].store(static_cast<float>(m.gain.at(ahead)), std::memory_order_relaxed);
            disp_sharp[i].store(m.sharp, std::memory_order_relaxed);
            disp_active[i].store(m.active, std::memory_order_relaxed);
        }
        disp_seq.fetch_add(1, std::memory_order_relaxed);
    }

    // ---------------------------------------------------------------- scene
    std::vector<gramsci::spk::Source> collectSources() const {
        std::vector<gramsci::spk::Source> res(static_cast<size_t>(mic_count));
        for (int i = 0; i < mic_count; ++i) {
            const Mic& m = mics[static_cast<size_t>(i)];
            res[static_cast<size_t>(i)].az = gramsci::spk::wrap180(static_cast<float>(m.azi.target));
            res[static_cast<size_t>(i)].el = static_cast<float>(std::clamp(m.elev.target, -90.0, 90.0));
            res[static_cast<size_t>(i)].r = 1.0f;
            res[static_cast<size_t>(i)].active = m.active;
        }
        return res;
    }

    void publish() {
        if (scene) scene->publishSources(collectSources());
    }

    void initScene() {
        gramsci::scene::Callbacks cb;
        cb.getSpeakersPrio = []() -> int { return gramsci::scene::PrioNone; };
        cb.getSourcesPrio = []() -> int { return gramsci::scene::PrioNone; };
        cb.onSrcFull = [this](const std::vector<gramsci::spk::Source>& list) {
            gramsci::StateLock lk(stateMutex());
            const int n = std::min(static_cast<int>(list.size()), mic_count);
            for (int i = 0; i < n; ++i) {
                setDirection(i, list[static_cast<size_t>(i)].az, list[static_cast<size_t>(i)].el, ramp_ms);
                mics[static_cast<size_t>(i)].active = list[static_cast<size_t>(i)].active;
                mics[static_cast<size_t>(i)].dirty = true;
            }
            syncDisplayAtomics(0);
            repaint(gramsci::LAYER_ALL);
        };
        cb.onSrcOne = [this](int idx, float az, float el, float, float, bool active, float ms, const std::string&) {
            gramsci::StateLock lk(stateMutex());
            if (idx < 0 || idx >= mic_count) return;
            setDirection(idx, az, el, ms > 0.0f ? ms : ramp_ms);
            mics[static_cast<size_t>(idx)].active = active;
            mics[static_cast<size_t>(idx)].dirty = true;
            syncDisplayAtomics(0);
            repaint(gramsci::LAYER_ALL);
        };
        cb.onSrcActive = [this](int idx, bool active) {
            gramsci::StateLock lk(stateMutex());
            if (idx < 0 || idx >= mic_count) return;
            mics[static_cast<size_t>(idx)].active = active;
            mics[static_cast<size_t>(idx)].dirty = true;
            syncDisplayAtomics(0);
            repaint(gramsci::LAYER_ALL);
        };
        scene = new gramsci::scene::Client();
        scene->init(gramsci::scene::Role::Enc, std::move(cb));
        if (!scene_name.empty() && scene_name != "none") scene->setScene(scene_name, hdr.canvas, false);
    }

    // ---------------------------------------------------------------- DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
        block = sp[0]->s_n;
        nin = std::max(1, static_cast<int>(sp[0]->s_nchans));
        order = std::min(amb::orderFromChannels(nin), amb::kMaxOrder);
        in = sp[0]->s_vec;
        const int nm = mic_count;
        dsp_nout = nm;
        if (split_out) {
            const int nsig = hdr.sigoutlets;
            for (int i = 0; i < nm && i < nsig; ++i) {
                signal_setmultiout(&sp[1 + i], 1);
                outs[i] = sp[1 + i]->s_vec;
            }
            if (nm > nsig)
                pd_error(&hdr.pd, "%s: with @split the object keeps its %d outlets; create it again for %d microphones", kObj, nsig, nm);
            dsp_nout = std::min(nm, nsig);
        } else {
            signal_setmultiout(&sp[1], nm);
            out = sp[1]->s_vec;
            for (int i = 0; i < nm; ++i) outs[i] = out + static_cast<size_t>(i) * block;
        }
        scratch.assign(static_cast<size_t>(nin) * block, 0.0f);
        acc.assign(static_cast<size_t>(block), 0.0f);
        wnew.assign(static_cast<size_t>(std::max(nin, amb::kMaxChannels)), 0.0f);
        for (int i = 0; i < kMaxMics; ++i) mics[static_cast<size_t>(i)].w.assign(static_cast<size_t>(std::max(nin, amb::kMaxChannels)), 0.0f);
        ready = block > 0;
        for (int i = 0; i < nm; ++i) {
            Mic& m = mics[static_cast<size_t>(i)];
            for (amb::Ramp* r : {&m.azi, &m.elev, &m.pat, &m.gain}) r->set(r->target);
            computeWeights(m, 0, m.w);
            m.dirty = false;
        }
        yaw.set(yaw.target);
        disp_eff_ord.store(effectiveOrder(), std::memory_order_relaxed);
        syncDisplayAtomics(0);
        repaint(gramsci::LAYER_ALL);
        dsp_add(&GrAmbMic::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrAmbMic*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const int n = block;
        const int nm = mic_count;
        if (!ready || n <= 0 || nm != dsp_nout) {
            for (int i = 0; i < dsp_nout; ++i)
                if (outs[i] && n > 0) std::memset(outs[i], 0, static_cast<size_t>(n) * sizeof(t_sample));
            return;
        }
        std::memcpy(scratch.data(), in, static_cast<size_t>(nin) * n * sizeof(t_sample));
        const float* sc = scratch.data();
        auto mix = [&](const std::vector<float>& wt, float* dst) {
            std::memset(dst, 0, static_cast<size_t>(n) * sizeof(float));
            for (int c = 0; c < nin; ++c) {
                const float a = wt[static_cast<size_t>(c)];
                if (a == 0.0f) continue;
                const float* src = sc + static_cast<size_t>(c) * n;
                for (int s = 0; s < n; ++s) dst[s] += a * src[s];
            }
        };
        bool moved = yaw.active();
        for (int i = 0; i < nm; ++i) {
            Mic& m = mics[static_cast<size_t>(i)];
            float* o = outs[i];
            if (changing(m)) {
                moved = true;
                computeWeights(m, n, wnew);
                mix(m.w, acc.data());
                mix(wnew, o);
                for (int s = 0; s < n; ++s)
                    o[s] = acc[static_cast<size_t>(s)] + (o[s] - acc[static_cast<size_t>(s)]) * (static_cast<float>(s + 1) / static_cast<float>(n));
                std::copy_n(wnew.data(), nin, m.w.data());
                m.dirty = false;
            } else {
                mix(m.w, o);
            }
            m.azi.advance(n);
            m.elev.advance(n);
            m.pat.advance(n);
            m.gain.advance(n);
        }
        yaw.advance(n);
        if (moved) syncDisplayAtomics(0);
    }

    // ---------------------------------------------------------------- size & timer
    void sizeTo(float w, float h) {
        setSize(w, h);
        expected_w = width();
        expected_h = height();
    }

    void setExpanded(bool on) {
        expanded = on;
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

    static void onGuiTick(GrAmbMic* self) {
        gramsci::StateLock lk(self->stateMutex());
        // (one channel is also what an inlet with nothing connected gets: the badge shows it, the console does not)
        if (self->mismatch() && self->nin > 1 && self->warned_sig != self->nin) {
            self->warned_sig = self->nin;
            const int io = ob::orderOf(self->nin);
            char hint[96] = "";
            if (io >= 0) std::snprintf(hint, sizeof hint, " (the input is order %d: ord %d, or ord auto)", io, io);
            pd_error(&self->hdr.pd, "[%s] the input has %d channels but order %d takes %d: %s%s", kObj, self->nin,
                     self->order_limit, amb::channelsForOrder(self->order_limit),
                     self->nin > amb::channelsForOrder(self->order_limit) ? "the extra channels are not used" : "the missing channels are silent", hint);
        } else if (!self->mismatch()) {
            self->warned_sig = -1;
        }
        const uint64_t seq = self->disp_seq.load(std::memory_order_relaxed);
        if (seq != self->last_seq) {
            self->last_seq = seq;
            self->repaint(gramsci::LAYER_MAIN);
        }
        clock_delay(self->gui_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }

    // ---------------------------------------------------------------- messages
    int ctrlOutlet() const { return hdr.sigoutlets; }

    void setCount(int n) {
        n = std::clamp(n, 1, kMaxMics);
        if (n == mic_count) return;
        const int before = mic_count;
        mic_count = n;
        for (int i = before; i < mic_count; ++i) {
            Mic& m = mics[static_cast<size_t>(i)];
            m = Mic();
            m.w.assign(static_cast<size_t>(std::max(nin, amb::kMaxChannels)), 0.0f);
            m.azi.set(before > 0 ? mics[static_cast<size_t>(before - 1)].azi.target : 0.0);
            m.dirty = true;
        }
        selected_mic = std::clamp(selected_mic, 0, mic_count - 1);
        if (dsp_nout > 0 && !split_out) canvas_update_dsp();
        publish();
    }

    void setDirection(int i, double az, double el, double ms) {
        Mic& m = mics[static_cast<size_t>(i)];
        m.azi.to(az, ms, sr);
        m.elev.to(std::clamp(el, -90.0, 90.0), ms, sr);
        m.dirty = true;
    }

    bool target(const t_atom& a, int& lo, int& hi) {
        if (a.a_type == A_SYMBOL) {
            const std::string s = amb::atomText(a);
            if (s == "all" || s == "*") { lo = 0; hi = mic_count; return true; }
            return false;
        }
        const int i = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&a)));
        if (i < 0 || i >= mic_count) {
            pd_error(&hdr.pd, "%s: microphone %d out of range (0..%d)", kObj, i, mic_count - 1);
            lo = hi = 0;
            return true;
        }
        lo = i;
        hi = i + 1;
        return true;
    }

    void outputInfo() {
        t_atom a[8];
        SETFLOAT(&a[0], static_cast<t_float>(mic_count));
        outletAnything(ctrlOutlet(), gensym("count"), 1, a);
        SETFLOAT(&a[0], static_cast<t_float>(effectiveOrder()));
        outletAnything(ctrlOutlet(), gensym("order"), 1, a);
        for (int i = 0; i < mic_count; ++i) {
            const Mic& m = mics[static_cast<size_t>(i)];
            SETFLOAT(&a[0], static_cast<t_float>(i));
            SETFLOAT(&a[1], static_cast<t_float>(m.azi.target));
            SETFLOAT(&a[2], static_cast<t_float>(m.elev.target));
            SETSYMBOL(&a[3], gensym(patternText(m.pat.target).c_str()));
            SETFLOAT(&a[4], static_cast<t_float>(m.sharp));
            SETFLOAT(&a[5], static_cast<t_float>(m.gain.target));
            SETFLOAT(&a[6], m.active ? 1.0f : 0.0f);
            outletAnything(ctrlOutlet(), gensym("mic"), 7, a);
        }
    }

    void stereoLayout(const std::string& kind, double angle, double pattern, bool hasAngle, bool hasPattern) {
        const double t = restoringState() ? 0.0 : ramp_ms;
        setCount(2);
        auto set = [&](int i, double az, double a, double ms) {
            Mic& m = mics[static_cast<size_t>(i)];
            m.azi.to(az, ms, sr);
            m.elev.to(0.0, ms, sr);
            m.pat.to(a, ms, sr);
            m.sharp = 1;
            m.active = true;
            m.gain.set(1.0);
            m.dirty = true;
        };
        if (kind == "xy" || kind == "ortf" || kind == "nos" || kind == "x/y") {
            const double ang = hasAngle ? angle : (kind == "ortf" ? 110.0 : 90.0);
            const double a = hasPattern ? pattern : 0.5;
            set(0, ang * 0.5, a, t);
            set(1, -ang * 0.5, a, t);
        } else if (kind == "blumlein") {
            const double ang = hasAngle ? angle : 90.0;
            set(0, ang * 0.5, 0.0, t);
            set(1, -ang * 0.5, 0.0, t);
        } else if (kind == "ms" || kind == "m/s") {
            set(0, 0.0, hasPattern ? pattern : 0.5, t);
            set(1, 90.0, 0.0, t);
        } else {
            pd_error(&hdr.pd, "%s: usage: stereo <xy|ortf|blumlein|ms> [angle] [pattern]", kObj);
            return;
        }
        publish();
    }

    void ringLayout(int count, double pattern, double offset, double elev) {
        const double t = restoringState() ? 0.0 : ramp_ms;
        count = std::clamp(count, 1, kMaxMics);
        setCount(count);
        for (int i = 0; i < count; ++i) {
            Mic& m = mics[static_cast<size_t>(i)];
            m.azi.to(gramsci::spk::wrap180(static_cast<float>(offset + 360.0 * i / count)), t, sr);
            m.elev.to(std::clamp(elev, -90.0, 90.0), t, sr);
            m.pat.to(pattern, t, sr);
            m.sharp = 1;
            m.active = true;
            m.gain.set(1.0);
            m.dirty = true;
        }
        publish();
    }

    void onBang(int) { outputInfo(); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string m = s ? s->s_name : "";
        if (!handle(m, argc, argv)) pd_error(&hdr.pd, "%s: no method for \"%s\"", kObj, m.c_str());
    }

    bool handle(const std::string& m, int argc, const t_atom* argv) {
        const double def_ms = restoringState() ? 0.0 : ramp_ms;
        auto ms = [&](int i) { return amb::isNum(argc, argv, i) ? std::max(0.0, static_cast<double>(amb::num(argv, i))) : def_ms; };
        auto val = [&](int i) { return static_cast<double>(amb::num(argv, i)); };
        auto fnum = [&](float d) { return amb::isNum(argc, argv, 0) ? amb::num(argv, 0) : d; };
        auto bad = [&](const char* usage) { pd_error(&hdr.pd, "%s: usage: %s", kObj, usage); };
        int lo = 0, hi = 0;

        if (m == "mics" || m == "count") {
            if (amb::isNum(argc, argv, 0)) setCount(static_cast<int>(val(0)));
            else bad("mics <1..64>");
        } else if (m == "mic") {
            if (argc < 3 || !target(argv[0], lo, hi) || !amb::isNum(argc, argv, 1) || !amb::isNum(argc, argv, 2)) {
                bad("mic <i> <azi> <elev> [pattern [sharp [gain]]]");
                return true;
            }
            if (hi > mic_count) hi = mic_count;
            for (int i = lo; i < hi; ++i) {
                Mic& mc = mics[static_cast<size_t>(i)];
                setDirection(i, val(1), val(2), def_ms);
                double a = 0.5;
                if (argc > 3 && parsePattern(argv[3], a)) mc.pat.to(a, def_ms, sr);
                if (amb::isNum(argc, argv, 4)) mc.sharp = std::clamp(static_cast<int>(val(4)), 1, amb::kMaxOrder);
                if (amb::isNum(argc, argv, 5)) mc.gain.to(val(5), def_ms, sr);
                mc.dirty = true;
            }
            publish();
        } else if (m == "azi" || m == "az" || m == "azimuth" || m == "elev" || m == "el" || m == "elevation") {
            if (argc < 2 || !target(argv[0], lo, hi) || !amb::isNum(argc, argv, 1)) {
                bad("azi|elev <i|all> <deg> [ms]");
                return true;
            }
            const bool isAz = m[0] == 'a';
            for (int i = lo; i < hi && i < mic_count; ++i) {
                Mic& mc = mics[static_cast<size_t>(i)];
                if (isAz) mc.azi.to(val(1), ms(2), sr);
                else mc.elev.to(std::clamp(val(1), -90.0, 90.0), ms(2), sr);
                mc.dirty = true;
            }
            publish();
        } else if (m == "pos" || m == "source") {
            if (argc < 3 || !target(argv[0], lo, hi) || !amb::isNum(argc, argv, 1) || !amb::isNum(argc, argv, 2)) {
                bad("pos <i|all> <azi> <elev> [rho [ms]]");
                return true;
            }
            for (int i = lo; i < hi && i < mic_count; ++i) setDirection(i, val(1), val(2), ms(4));
            publish();
        } else if (m == "pattern" || m == "pat") {
            double a = 0.5;
            if (argc < 2 || !target(argv[0], lo, hi) || !parsePattern(argv[1], a)) {
                bad("pattern <i|all> <omni|subcardioid|cardioid|supercardioid|hypercardioid|figure8|0..1> [ms]");
                return true;
            }
            for (int i = lo; i < hi && i < mic_count; ++i) {
                mics[static_cast<size_t>(i)].pat.to(a, ms(2), sr);
                mics[static_cast<size_t>(i)].dirty = true;
            }
        } else if (m == "sharp") {
            if (argc < 2 || !target(argv[0], lo, hi) || !amb::isNum(argc, argv, 1)) { bad("sharp <i|all> <1..8>"); return true; }
            for (int i = lo; i < hi && i < mic_count; ++i) {
                mics[static_cast<size_t>(i)].sharp = std::clamp(static_cast<int>(val(1)), 1, amb::kMaxOrder);
                mics[static_cast<size_t>(i)].dirty = true;
            }
        } else if (m == "gain") {
            if (argc < 2 || !target(argv[0], lo, hi) || !amb::isNum(argc, argv, 1)) { bad("gain <i|all> <linear> [ms]"); return true; }
            for (int i = lo; i < hi && i < mic_count; ++i) {
                mics[static_cast<size_t>(i)].gain.to(val(1), ms(2), sr);
                mics[static_cast<size_t>(i)].dirty = true;
            }
        } else if (m == "active") {
            if (argc < 2 || !target(argv[0], lo, hi)) { bad("active <i|all> <0|1>"); return true; }
            for (int i = lo; i < hi && i < mic_count; ++i) {
                mics[static_cast<size_t>(i)].active = amb::num(argv, 1) != 0.0f;
                mics[static_cast<size_t>(i)].dirty = true;
            }
            publish();
        } else if (m == "rho" || m == "spread") {
            return true;
        } else if (m == "yaw") {
            if (!amb::isNum(argc, argv, 0)) { bad("yaw <deg> [ms]"); return true; }
            yaw.to(val(0), ms(1), sr);
            for (int i = 0; i < mic_count; ++i) mics[static_cast<size_t>(i)].dirty = true;
        } else if (m == "stereo") {
            const std::string kind = argc > 0 ? amb::atomText(argv[0]) : "";
            double pat = 0.5;
            const bool hasAngle = amb::isNum(argc, argv, 1);
            const bool hasPat = argc > 2 && parsePattern(argv[2], pat);
            stereoLayout(kind, hasAngle ? val(1) : 0.0, pat, hasAngle, hasPat);
        } else if (m == "ring") {
            double pat = 0.5;
            if (!amb::isNum(argc, argv, 0)) { bad("ring <n> [pattern [offset [elev]]]"); return true; }
            if (argc > 1) parsePattern(argv[1], pat);
            ringLayout(static_cast<int>(val(0)), pat, amb::isNum(argc, argv, 2) ? val(2) : 0.0,
                       amb::isNum(argc, argv, 3) ? val(3) : 0.0);
        } else if (m == "ord" || m == "order") {
            if (argc > 0 && amb::atomText(argv[0]) == "auto") order_limit = -1;
            else if (amb::isNum(argc, argv, 0) && val(0) >= -1 && val(0) <= amb::kMaxOrder) order_limit = static_cast<int>(val(0));
            else bad("ord <auto|0..8>");
            for (int i = 0; i < mic_count; ++i) mics[static_cast<size_t>(i)].dirty = true;
            if (ready) disp_eff_ord.store(effectiveOrder(), std::memory_order_relaxed);
        } else if (m == "ord_num") {
            if (amb::isNum(argc, argv, 0)) order_limit = std::clamp(static_cast<int>(val(0)), -1, amb::kMaxOrder);
            for (int i = 0; i < mic_count; ++i) mics[static_cast<size_t>(i)].dirty = true;
            if (ready) disp_eff_ord.store(effectiveOrder(), std::memory_order_relaxed);
        } else if (m == "format" || m == "norm") {
            if (argc > 0 && argv[0].a_type == A_FLOAT) {
                const int idx = std::clamp(static_cast<int>(val(0)), 0, 3);
                fmt = static_cast<amb::Fmt>(idx);
                for (int i = 0; i < mic_count; ++i) mics[static_cast<size_t>(i)].dirty = true;
                if (ready) disp_eff_ord.store(effectiveOrder(), std::memory_order_relaxed);
            } else {
                amb::Fmt f;
                if (argc > 0 && amb::parseFmt(amb::atomText(argv[0]), f)) {
                    fmt = f;
                    for (int i = 0; i < mic_count; ++i) mics[static_cast<size_t>(i)].dirty = true;
                    if (ready) disp_eff_ord.store(effectiveOrder(), std::memory_order_relaxed);
                } else {
                    bad("format <ambix|n3d|maxn|fuma>");
                }
            }
        } else if (m == "ramp") {
            if (amb::isNum(argc, argv, 0)) ramp_ms = std::max(0.0, val(0));
            else bad("ramp <ms>");
        } else if (m == "scene") {
            scene_name = argc > 0 ? gramsci::atomsToText(argc, argv) : "none";
            if (scene) scene->setScene(scene_name, hdr.canvas, false);
        } else if (m == "info") {
            outputInfo();
            return true;
        } else if (m == "select" || m == "sel") {
            if (amb::isNum(argc, argv, 0)) selected_mic = std::clamp(static_cast<int>(val(0)), 0, mic_count - 1);
        } else if (m == "sel_azi") {
            if (amb::isNum(argc, argv, 0)) {
                mics[static_cast<size_t>(selected_mic)].azi.to(val(0), def_ms, sr);
                mics[static_cast<size_t>(selected_mic)].dirty = true;
                publish();
            }
        } else if (m == "sel_elev") {
            if (amb::isNum(argc, argv, 0)) {
                mics[static_cast<size_t>(selected_mic)].elev.to(std::clamp(val(0), -90.0, 90.0), def_ms, sr);
                mics[static_cast<size_t>(selected_mic)].dirty = true;
                publish();
            }
        } else if (m == "sel_pat") {
            double a = 0.5;
            if (argc > 0 && parsePattern(argv[0], a)) {
                mics[static_cast<size_t>(selected_mic)].pat.to(a, def_ms, sr);
                mics[static_cast<size_t>(selected_mic)].dirty = true;
            }
        } else if (m == "sel_sharp") {
            if (amb::isNum(argc, argv, 0)) {
                mics[static_cast<size_t>(selected_mic)].sharp = std::clamp(static_cast<int>(val(0)), 1, amb::kMaxOrder);
                mics[static_cast<size_t>(selected_mic)].dirty = true;
            }
        } else if (m == "sel_gain") {
            if (amb::isNum(argc, argv, 0)) {
                mics[static_cast<size_t>(selected_mic)].gain.to(std::clamp(val(0), 0.0, 4.0), def_ms, sr);
                mics[static_cast<size_t>(selected_mic)].dirty = true;
            }
        } else if (m == "sel_active") {
            mics[static_cast<size_t>(selected_mic)].active = fnum(1.0f) != 0.0f;
            mics[static_cast<size_t>(selected_mic)].dirty = true;
            publish();
        } else if (m == "expand") {
            setExpanded(argc == 0 || fnum(1.0f) != 0.0f);
            return true;
        } else if (m == "collapse") {
            setExpanded(false);
            return true;
        } else if (m == "expanded") {
            setExpanded(fnum(1.0f) != 0.0f);
            return true;
        } else if (m == "expandheight") {
            expanded_height = std::clamp(fnum(196.0f), kMinExpanded, 800.0f);
            if (expanded) setExpanded(true);
            return true;
        } else if (m == "guifps" || m == "fps") {
            if (amb::isNum(argc, argv, 0) && amb::num(argv, 0) > 0.0f) setGuiFps(std::clamp(amb::num(argv, 0), 1.0f, 120.0f));
            return true;
        } else if (m == "dark") {
            dark = fnum(1.0f) != 0.0f;
            clearThemeName();
        } else {
            return false;
        }

        if (!ready) {
            for (int i = 0; i < mic_count; ++i) {
                Mic& mc = mics[static_cast<size_t>(i)];
                for (amb::Ramp* r : {&mc.azi, &mc.elev, &mc.pat, &mc.gain}) r->set(r->target);
            }
            yaw.set(yaw.target);
        }
        syncDisplayAtomics(0);
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    // ---------------------------------------------------------------- properties, keep & presets
    void declareProperties(PropertyBuilder& b) {
        const Mic& sm = mics[static_cast<size_t>(std::clamp(selected_mic, 0, mic_count - 1))];
        b.section("Array");
        if (!split_out) b.addInt("Microphones", "mics", mic_count, 1, kMaxMics);
        b.addFloat("Array yaw (deg)", "yaw", static_cast<float>(yaw.target), -360.0f, 360.0f);
        b.addInt("Max order (-1 = auto)", "ord_num", order_limit, -1, amb::kMaxOrder);
        b.addCombo("Input format", "format", static_cast<int>(fmt), {"ambix", "n3d", "maxn", "fuma"});
        b.addFloat("Ramp (ms)", "ramp", static_cast<float>(ramp_ms), 0.0f, 10000.0f);
        b.addText("Scene (name or none)", "scene", scene_name.c_str());

        b.section("Selected mic");
        b.addInt("Mic index", "sel", selected_mic, 0, std::max(0, mic_count - 1));
        b.addFloat("Azimuth (deg)", "sel_azi", static_cast<float>(sm.azi.target), -180.0f, 180.0f);
        b.addFloat("Elevation (deg)", "sel_elev", static_cast<float>(sm.elev.target), -90.0f, 90.0f);
        b.addFloat("Pattern (0=fig8..1=omni)", "sel_pat", static_cast<float>(sm.pat.target), 0.0f, 1.0f);
        b.addInt("Sharpness (order)", "sel_sharp", sm.sharp, 1, amb::kMaxOrder);
        b.addFloat("Gain", "sel_gain", static_cast<float>(sm.gain.target), 0.0f, 4.0f);
        b.addBool("Active", "sel_active", sm.active);

        b.section("View");
        b.addBool("Expanded", "expanded", expanded);
        b.addInt("Expanded height", "expandheight", static_cast<int>(expanded_height), static_cast<int>(kMinExpanded), 800);
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        handle(method, argc, argv);
    }

    bool savesProperty(const std::string& m) const {
        return m != "mics" && m != "ord_num" && m != "sel" && m != "sel_azi" && m != "sel_elev" &&
               m != "sel_pat" && m != "sel_sharp" && m != "sel_gain" && m != "sel_active";
    }

    void saveState(StateWriter& w) {
        if (!split_out) w.msg("mics", {static_cast<float>(mic_count)});
        for (int i = 0; i < mic_count; ++i) {
            const Mic& m = mics[static_cast<size_t>(i)];
            w.msg("mic", {static_cast<float>(i), static_cast<float>(m.azi.target), static_cast<float>(m.elev.target),
                          static_cast<float>(m.pat.target), static_cast<float>(m.sharp), static_cast<float>(m.gain.target)});
            w.msg("active", {static_cast<float>(i), m.active ? 1.0f : 0.0f});
        }
        w.msg("select", {static_cast<float>(selected_mic)});
    }

    void savePreset(StateWriter& w) {
        w.msg("ramp", {static_cast<float>(ramp_ms)});
        w.msg("format", Atoms().s(amb::fmtName(fmt)));
        if (order_limit < 0) w.msg("ord", Atoms().s("auto"));
        else w.msg("ord", {static_cast<float>(order_limit)});
        if (!split_out) w.msg("mics", {static_cast<float>(mic_count)});
        w.msg("yaw", {static_cast<float>(yaw.target), 0.0f});
        for (int i = 0; i < mic_count; ++i) {
            const Mic& m = mics[static_cast<size_t>(i)];
            w.msg("mic", {static_cast<float>(i), static_cast<float>(m.azi.target), static_cast<float>(m.elev.target),
                          static_cast<float>(m.pat.target), static_cast<float>(m.sharp), static_cast<float>(m.gain.target)});
            w.msg("active", {static_cast<float>(i), m.active ? 1.0f : 0.0f});
        }
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { handle(s ? s : "", argc, argv); }

    // the order chosen after creation always goes with the patch
    void saveLayout(StateWriter& w) {
        if (order_limit != ord_args) w.msg("ord", order_limit < 0 ? Atoms().s("auto") : Atoms{static_cast<float>(order_limit)});
    }

    // ---------------------------------------------------------------- order
    bool mismatch() const { return nin > 0 && order_limit >= 0 && nin != amb::channelsForOrder(order_limit); }
    std::string badgeText() const { return ob::text(order_limit, false, nin, nin); }
    ob::Colors badgeColors() const { return {c_header, c_bg, c_border, c_text, c_sel, c_warn}; }

    void setOrder(int o) {
        if (o == order_limit) return;
        order_limit = o;
        for (int i = 0; i < mic_count; ++i) mics[static_cast<size_t>(i)].dirty = true;
        if (ready) disp_eff_ord.store(effectiveOrder(), std::memory_order_relaxed);
        repaint(gramsci::LAYER_ALL);
        t_atom a;
        if (o < 0) SETSYMBOL(&a, gensym("auto"));
        else SETFLOAT(&a, static_cast<float>(o));
        outletAnything(ctrlOutlet(), gensym("ord"), 1, &a);
    }

    // header: the name of the object, the order badge, then the values; the name goes first when it does not fit
    float headerHeight() const { return expanded ? kHeaderH : static_cast<float>(height()); }
    float badgeWidth() const { return textWidth(badgeText(), ob::kFont) + 20.0f; }
    bool nameFits(float W) const { return W >= 32.0f + textWidth(kObj, 9.0f) + badgeWidth() + 175.0f; }
    ob::Box badgeAt(float W) const {
        ob::Box b = ob::badgeBox(*this, 0.0f, headerHeight(), badgeText());
        b.x = nameFits(W) ? 16.0f + textWidth(kObj, 9.0f) : 8.0f;
        return b;
    }
    float cellsStart(float W) const {
        const ob::Box b = badgeAt(W);
        return b.x + b.w + 8.0f;
    }

    void openMenu(bool open) {
        menu = {};
        menu.open = open;
        if (open && !expanded) {
            menu_opened = true;
            setExpanded(true);
        } else if (!open && menu_opened) {
            menu_opened = false;
            setExpanded(false);
        }
        repaint(gramsci::LAYER_ALL);
    }

    void mouseMoved(float x, float y, int) {
        if (!menu.open) return;
        const int c = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), kHeaderH, false, x, y);
        if (c != menu.hover) {
            menu.hover = c;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void pressMenu(float x, float y) {
        const int code = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), kHeaderH, false, x, y);
        openMenu(false);
        if (code == ob::kNone) return;
        setOrder(code == ob::kAuto ? -1 : code);
        if (hdr.canvas) canvas_dirty(hdr.canvas, 1);
    }
    void presetOutput() { outputInfo(); }

    // ---------------------------------------------------------------- drawing
    struct Cell { float x, w; };

    void headerLayout(float W, int nm, Cell& csel, Cell& cpat, Cell& cshp, Cell& cyaw) const {
        const float right = W - 22.0f;
        const float start = cellsStart(W);
        const float selW = nm > 1 ? 26.0f : 0.0f;
        csel = {start, selW};
        const float rest = std::max(90.0f, right - start - selW - 2.0f);
        const float patW = rest * 0.44f;
        const float shpW = rest * 0.24f;
        const float yawW = rest - patW - shpW;
        cpat = {start + selW + 2.0f, patW - 2.0f};
        cshp = {cpat.x + patW, shpW - 2.0f};
        cyaw = {cshp.x + shpW, yawW - 2.0f};
    }

    void drawArrow(gramsci::Graphics& g, float W, float H) const {
        const float ax = W - 12.0f, ay = H * 0.5f;
        const float d = expanded ? 2.0f : -2.0f;
        gramsci::Path p(ax - 3.5f, ay + d);
        p.lineTo(ax, ay - d);
        p.lineTo(ax + 3.5f, ay + d);
        g.setColor(c_dim);
        g.strokePath(p, 1.4f);
    }

    static void polarToScreen(float azDeg, float rad, float cx, float cy, float& sx, float& sy) {
        const float a = azDeg * 0.017453292519943295f;
        sx = cx - rad * std::sin(a);
        sy = cy - rad * std::cos(a);
    }

    void drawMicLobe(gramsci::Graphics& g, int idx, bool isSel, float cx, float cy, float R, float ydeg, int effOrd) const {
        const float az = disp_azi[idx].load(std::memory_order_relaxed) + ydeg;
        const float el = disp_elev[idx].load(std::memory_order_relaxed);
        const float a = std::clamp(disp_pat[idx].load(std::memory_order_relaxed), 0.0f, 1.0f);
        const float gn = std::clamp(disp_gain[idx].load(std::memory_order_relaxed), 0.0f, 2.0f);
        const int reqSharp = disp_sharp[idx].load(std::memory_order_relaxed);
        const bool act = disp_active[idx].load(std::memory_order_relaxed);
        const int useSharp = effOrd >= 0 ? std::clamp(reqSharp, 1, std::max(1, effOrd)) : reqSharp;
        const bool iso = (effOrd == 0);
        const float elScale = std::max(0.25f, std::cos(el * 0.017453292519943295f));

        constexpr int kPts = 96;
        constexpr float kTwoPi = 6.28318530718f;
        float rvals[kPts];
        for (int k = 0; k < kPts; ++k) {
            const float th = kTwoPi * k / kPts;
            if (iso) {
                rvals[k] = a;
            } else {
                const float base = a + (1.0f - a) * std::cos(th);
                const float mag = std::pow(std::fabs(base), static_cast<float>(useSharp));
                rvals[k] = (base < 0.0f && (useSharp & 1) != 0) ? -mag : mag;
            }
        }

        const gramsci::Color posCol = isSel ? c_accent : c_graph;
        const float fillA = (act ? 1.0f : 0.35f) * (isSel ? 0.22f : 0.09f);
        const float lineA = (act ? 1.0f : 0.35f) * (isSel ? 0.92f : 0.50f);
        const float lw = isSel ? 1.8f : 1.0f;

        auto drawSign = [&](bool positive, const gramsci::Color& col) {
            int k = 0;
            while (k < kPts) {
                const bool match = positive ? (rvals[k] > 1e-3f) : (rvals[k] < -1e-3f);
                if (!match) { ++k; continue; }
                gramsci::Path fillP(cx, cy);
                gramsci::Path strokeP;
                bool first = true;
                while (k < kPts && (positive ? (rvals[k] > 1e-3f) : (rvals[k] < -1e-3f))) {
                    const float mag = std::min(1.25f, std::fabs(rvals[k]) * gn * elScale);
                    const float rad = R * mag;
                    const float angDeg = az + (360.0f * k / kPts);
                    float sx, sy;
                    polarToScreen(angDeg, rad, cx, cy, sx, sy);
                    fillP.lineTo(sx, sy);
                    if (first) { strokeP.moveTo(sx, sy); first = false; }
                    else strokeP.lineTo(sx, sy);
                    ++k;
                }
                // close smoothly to center if partial lobe, or wrap if full 360
                const bool full = (k == kPts) && (positive ? (rvals[0] > 1e-3f) : (rvals[0] < -1e-3f));
                if (full) {
                    const float mag0 = std::min(1.25f, std::fabs(rvals[0]) * gn * elScale);
                    float sx0, sy0;
                    polarToScreen(az, R * mag0, cx, cy, sx0, sy0);
                    fillP.lineTo(sx0, sy0);
                    strokeP.lineTo(sx0, sy0);
                } else {
                    fillP.lineTo(cx, cy);
                }
                fillP.close();
                g.setColor(col.withAlpha(fillA));
                g.fillPath(fillP);
                g.setColor(col.withAlpha(lineA));
                g.strokePath(strokeP, lw);
            }
        };
        drawSign(true, posCol);
        drawSign(false, c_warn);

        // aiming axis and numbered handle
        float hx, hy;
        const float hrad = R * std::clamp(gn * elScale, 0.25f, 1.05f);
        polarToScreen(az, hrad, cx, cy, hx, hy);
        g.setColor(posCol.withAlpha(lineA));
        g.drawLine(cx, cy, hx, hy, isSel ? 1.5f : 1.0f);
        const float dr = isSel ? 5.0f : 3.6f;
        g.setColor(act ? posCol : c_dim);
        g.fillEllipse(hx - dr, hy - dr, 2.0f * dr, 2.0f * dr);
        if (disp_count.load(std::memory_order_relaxed) > 1) {
            char nb[12];
            std::snprintf(nb, sizeof nb, "%d", idx);
            g.setColor(isSel ? c_text : c_dim);
            g.drawText(nb, hx + dr + 2.0f, hy - 5.0f, 16.0f, 8.5f);
        }
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float hh = expanded ? kHeaderH : H;

        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 6.0f);
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, hh - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, hh, W - 1.0f, hh, 1.0f);
        }

        const int nm = disp_count.load(std::memory_order_relaxed);
        const int sel = std::clamp(selected_mic, 0, std::max(0, nm - 1));
        const float yv = disp_yaw.load(std::memory_order_relaxed);
        const float sp = disp_pat[sel].load(std::memory_order_relaxed);
        const int sshp = disp_sharp[sel].load(std::memory_order_relaxed);
        const float saz = disp_azi[sel].load(std::memory_order_relaxed);
        const float sel_el = disp_elev[sel].load(std::memory_order_relaxed);
        const bool sact = disp_active[sel].load(std::memory_order_relaxed);
        const int effOrd = disp_eff_ord.load(std::memory_order_relaxed);

        const float cy = hh * 0.5f;
        if (nameFits(W)) drawObjectName(g, kObj, 8.0f, cy, 8.5f, c_text, c_header);
        ob::drawBadge(*this, g, badgeAt(W), badgeText(), mismatch(), menu.open, badgeColors());

        Cell csel, cpat, cshp, cyaw;
        headerLayout(W, nm, csel, cpat, cshp, cyaw);

        if (nm > 1) {
            char sb[12];
            std::snprintf(sb, sizeof sb, "#%d", sel);
            g.setColor(c_sel);
            drawTextCY(g, sb, csel.x, cy, csel.w, 10.0f);
        }
        g.setColor(sact ? c_text : c_dim);
        drawTextCY(g, patternText(sp, true), cpat.x, cy, cpat.w, 10.0f);

        char shb[12];
        std::snprintf(shb, sizeof shb, "^%d", sshp);
        g.setColor(sshp > 1 ? c_sel : c_text);
        drawTextCY(g, shb, cshp.x, cy, cshp.w, 10.0f);

        char yb[20];
        std::snprintf(yb, sizeof yb, "Y%.0f", static_cast<double>(std::round(yv) == 0.0f ? 0.0f : std::round(yv)));
        g.setColor(std::fabs(yv) > 0.25f ? c_sel : c_dim);
        drawTextCY(g, yb, cyaw.x, cy, cyaw.w, 10.0f);

        drawArrow(g, W, hh);

        if (expanded) {
            g.setColor(c_border);
            g.drawLine(0.0f, hh, W, hh, 1.0f);

            const float bodyH = H - hh;
            const float cx = W * 0.5f;
            const float cy2 = hh + bodyH * 0.5f - 4.0f;
            const float R = std::max(24.0f, std::min(W - 32.0f, bodyH - 30.0f) * 0.44f);

            // polar grid
            g.setColor(c_grid.withAlpha(0.55f));
            g.strokeEllipse(cx - R * 0.5f, cy2 - R * 0.5f, R, R, 0.8f);
            g.drawLine(cx - R, cy2, cx + R, cy2, 0.8f);
            g.drawLine(cx, cy2 - R, cx, cy2 + R, 0.8f);
            g.setColor(c_border);
            g.strokeEllipse(cx - R, cy2 - R, 2.0f * R, 2.0f * R, 1.0f);

            g.setColor(c_dim.withAlpha(0.75f));
            g.drawText("F", cx - 3.0f, cy2 - R - 11.0f, 12.0f, 8.5f);
            g.drawText("L", cx - R - 10.0f, cy2 - 5.0f, 12.0f, 8.5f);
            g.drawText("R", cx + R + 3.0f, cy2 - 5.0f, 12.0f, 8.5f);

            // draw unselected mics first, selected mic on top
            for (int i = 0; i < nm; ++i) {
                if (i != sel) drawMicLobe(g, i, false, cx, cy2, R, yv, effOrd);
            }
            if (nm > 0) drawMicLobe(g, sel, true, cx, cy2, R, yv, effOrd);

            // bottom status
            char left[64], right[40];
            std::snprintf(left, sizeof left, "#%d  %.0f, %.0f  %s", sel, static_cast<double>(saz),
                          static_cast<double>(sel_el), patternText(sp, true).c_str());
            if (effOrd >= 0) std::snprintf(right, sizeof right, "O%d %s", effOrd, amb::fmtName(fmt));
            else std::snprintf(right, sizeof right, "%s", amb::fmtName(fmt));
            g.setColor(c_dim);
            g.drawText(left, 8.0f, H - 14.0f, W * 0.65f, 9.0f);
            const float rw = textWidth(right, 9.0f);
            g.drawText(right, W - rw - 8.0f, H - 14.0f, rw + 4.0f, 9.0f);
        }

        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
        if (menu.open) ob::drawMenu(*this, g, W, H, kHeaderH, ob::selectedCode(order_limit, false), menu.hover, false, badgeColors());
    }

    // ---------------------------------------------------------------- mouse
    static bool hitCell(const Cell& c, float x) { return c.w > 0.0f && x >= c.x && x < c.x + c.w; }

    static double nextPattern(double cur) {
        static constexpr double kVals[] = {1.0, 0.7, 0.5, 0.366, 0.25, 0.0};
        for (int i = 0; i < 6; ++i) {
            if (std::fabs(cur - kVals[i]) < 0.04) return kVals[(i + 1) % 6];
        }
        return 0.5;
    }

    void mousePressed(float x, float y, int, int mods) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float hh = expanded ? kHeaderH : H;
        const bool dbl = (mods & 4) != 0;
        const int sel = std::clamp(selected_mic, 0, mic_count - 1);

        drag_kind = DragNone;
        drag_moved = false;
        drag_x0 = x;
        drag_y0 = y;

        if (menu.open) {
            pressMenu(x, y);
            return;
        }
        if (y < hh && badgeAt(W).contains(x, y)) {
            openMenu(true);
            return;
        }
        if (y < hh) {
            if (x >= W - 22.0f) {
                setExpanded(!expanded);
                return;
            }
            Cell csel, cpat, cshp, cyaw;
            headerLayout(W, mic_count, csel, cpat, cshp, cyaw);
            if (hitCell(csel, x)) {
                selected_mic = (sel + 1) % mic_count;
                repaint(gramsci::LAYER_ALL);
                return;
            }
            if (hitCell(cpat, x)) {
                drag_kind = DragPat;
                drag_v0 = mics[static_cast<size_t>(sel)].pat.target;
                return;
            }
            if (hitCell(cshp, x)) {
                drag_kind = DragSharp;
                drag_v0 = mics[static_cast<size_t>(sel)].sharp;
                return;
            }
            if (hitCell(cyaw, x)) {
                if (dbl) {
                    beginEdit();
                    yaw.to(0.0, ramp_ms, sr);
                    for (int i = 0; i < mic_count; ++i) mics[static_cast<size_t>(i)].dirty = true;
                    syncDisplayAtomics(0);
                    repaint(gramsci::LAYER_ALL);
                    return;
                }
                drag_kind = DragYaw;
                drag_v0 = yaw.target;
                return;
            }
            if (!expanded) setExpanded(true);
            return;
        }

        // expanded polar plot
        const float bodyH = H - hh;
        const float cx = W * 0.5f;
        const float cy2 = hh + bodyH * 0.5f - 4.0f;
        const float R = std::max(24.0f, std::min(W - 32.0f, bodyH - 30.0f) * 0.44f);
        const float yv = static_cast<float>(yaw.target);

        if (dbl) {
            beginEdit();
            Mic& mc = mics[static_cast<size_t>(sel)];
            mc.pat.to(nextPattern(mc.pat.target), ramp_ms, sr);
            mc.dirty = true;
            syncDisplayAtomics(0);
            repaint(gramsci::LAYER_ALL);
            return;
        }

        // select closest mic handle if clicked near one
        int best = sel;
        float bestD = 18.0f;
        for (int i = 0; i < mic_count; ++i) {
            const Mic& m = mics[static_cast<size_t>(i)];
            const float elScale = std::max(0.25f, std::cos(static_cast<float>(m.elev.target) * 0.0174532925f));
            const float hrad = R * std::clamp(static_cast<float>(m.gain.target) * elScale, 0.25f, 1.05f);
            float hx, hy;
            polarToScreen(static_cast<float>(m.azi.target) + yv, hrad, cx, cy2, hx, hy);
            const float d = std::hypot(x - hx, y - hy);
            if (d < bestD) { bestD = d; best = i; }
        }
        selected_mic = best;
        drag_kind = DragPolar;
        if (mods & 1) drag_v0 = mics[static_cast<size_t>(selected_mic)].pat.target;
        else if (mods & 2) drag_v0 = mics[static_cast<size_t>(selected_mic)].elev.target;
        repaint(gramsci::LAYER_ALL);
    }

    void mouseDragged(float x, float y, float, float, int mods) {
        if (drag_kind == DragNone) return;
        if (std::hypot(x - drag_x0, y - drag_y0) > 2.0f) drag_moved = true;
        beginEdit();
        gramsci::StateLock lk(stateMutex());
        const int sel = std::clamp(selected_mic, 0, mic_count - 1);
        Mic& mc = mics[static_cast<size_t>(sel)];
        const bool shift = (mods & 1) != 0;
        const bool alt = (mods & 2) != 0;

        if (drag_kind == DragPat) {
            mc.pat.to(std::clamp(drag_v0 + (drag_y0 - y) * 0.008, 0.0, 1.0), 0.0, sr);
            mc.dirty = true;
        } else if (drag_kind == DragSharp) {
            mc.sharp = std::clamp(static_cast<int>(std::lround(drag_v0 + (drag_y0 - y) * 0.08)), 1, amb::kMaxOrder);
            mc.dirty = true;
        } else if (drag_kind == DragYaw) {
            const float step = shift ? 0.1f : 0.8f;
            yaw.to(std::clamp(drag_v0 + (drag_y0 - y) * step, -360.0, 360.0), 0.0, sr);
            for (int i = 0; i < mic_count; ++i) mics[static_cast<size_t>(i)].dirty = true;
        } else if (drag_kind == DragPolar) {
            if (shift) {
                mc.pat.to(std::clamp(drag_v0 + (drag_y0 - y) * 0.008, 0.0, 1.0), 0.0, sr);
                mc.dirty = true;
            } else if (alt) {
                mc.elev.to(std::clamp(drag_v0 + (drag_y0 - y) * 0.7, -90.0, 90.0), 0.0, sr);
                mc.dirty = true;
                publish();
            } else {
                const float W = static_cast<float>(width()), H = static_cast<float>(height());
                const float hh = expanded ? kHeaderH : H;
                const float cx = W * 0.5f, cy2 = hh + (H - hh) * 0.5f - 4.0f;
                const double az = gramsci::spk::wrap180(std::atan2(-(x - cx), -(y - cy2)) * 57.2957795f - static_cast<float>(yaw.target));
                mc.azi.to(az, 0.0, sr);
                mc.dirty = true;
                publish();
            }
        }
        syncDisplayAtomics(0);
        repaint(gramsci::LAYER_ALL);
    }

    void mouseReleased(float, float, int) {
        if (drag_kind == DragPat && !drag_moved) {
            beginEdit();
            gramsci::StateLock lk(stateMutex());
            const int sel = std::clamp(selected_mic, 0, mic_count - 1);
            Mic& mc = mics[static_cast<size_t>(sel)];
            mc.pat.to(nextPattern(mc.pat.target), ramp_ms, sr);
            mc.dirty = true;
            syncDisplayAtomics(0);
            repaint(gramsci::LAYER_ALL);
        }
        drag_kind = DragNone;
    }
};

namespace {
void registerAmbMic() {
    static bool done = false;
    if (done) return;
    done = true;
    GrAmbMic::registerClass("gr.amb.mic~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
}  // namespace

extern "C" void setup_gr0x2eamb0x2emic_tilde(void) { registerAmbMic(); }
extern "C" void setup_gr0x2eamb0x2emic0x7e(void) { registerAmbMic(); }
