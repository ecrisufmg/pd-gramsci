/**
 * @file bufgrain_tilde.cpp
 * @brief gr.bufgrain~ and gr.spat.bufgrain~ - granular synthesis from a buffer (a Pd array, or the channels of a
 *        [gr.buf~]), every grain with its own parameters. One source file, built twice:
 *          gr.bufgrain~       the grains are panned over N output channels (pan -1..1)
 *          gr.spat.bufgrain~  (-DGR_SPAT_GRAIN) the grains are placed by azimuth, elevation and distance and sent
 *                             to an Ambisonics bus (the coefficients of gr.spat.amb.enc~) or to loudspeakers by
 *                             VBAP, DBAP or pairwise panning (the engine of gr.spat.pan~)
 *
 * [gr.bufgrain~ <buffer> <channels>]   [gr.spat.bufgrain~ <buffer> <order>]
 *
 * Grains start from a message or by themselves:
 *   - grain <pos> [dur] [rate] [dB] [pan] [env]      (spat: grain <pos> [dur] [rate] [dB] [azi] [el] [rho] [env])
 *     or by name: grain pos 0.2 dur 50 rate 1.5 db -6 pan -0.5 env gauss chan 0 at 100 st 7
 *     What is left out takes the current value of the object, without jitter.
 *   - every random parameter (pos dur rate st db, pan | azi el rho spread) has the same three forms:
 *       <par> x       one absolute value (the centre of the random interval; the deviation is kept)
 *       j<par> x      the random deviation around it (+-; jdur is a fraction, jrate/jst semitones)
 *       r<par> a b    the interval itself, from a to b (the centre and deviation follow); <par>min / <par>max move one end
 *     rate is random on a log scale: [rrate lo hi] = [rate sqrt(lo*hi)] + [jrate 6*log2(hi/lo)]; the interval cannot
 *     include 0, mix directions with rev.
 *   - trig (or bang): one grain with the current values and their jitter. A float is a grain at that position.
 *   - auto 1: grains at "density" per second, every parameter with its own jitter (jpos, jdur...), the position
 *     advancing by "scan" per second.
 * At most "voices" grains sound at the same time and nothing is allocated on the audio thread; with "steal 1" a new
 * grain takes the place of the oldest one (released within 2 ms), otherwise it is dropped.
 */

#include "gramsci.hpp"
#include "gr_grain.h"

#ifdef GR_SPAT_GRAIN
#include "gr_amb.h"
#include "gr_ordbadge.h"
#include "gr_plane.h"
#include "gr_scene.h"
#include "gr_sphere.h"
#include "gr_spk.h"
#include "gr_spk_engine.h"
#endif

#include <atomic>
#include <chrono>
#include <cstring>

static_assert(sizeof(t_sample) == sizeof(float), "gr.bufgrain~ needs single precision signals");

namespace grain = gramsci::grain;
#ifdef GR_SPAT_GRAIN
namespace amb = gramsci::amb;
namespace ob = gramsci::ordbadge;
#endif

// the two externals are separate images but their template statics are weak symbols, which macOS coalesces across
// images: each needs a class name of its own, or the second one loaded would reuse the first one's class
#ifdef GR_SPAT_GRAIN
#define GrBufGrain GrSpatBufGrain
#endif

class GrBufGrain : public gramsci::Object<GrBufGrain> {
public:
#ifdef GR_SPAT_GRAIN
    static constexpr bool kSpat = true;
    static constexpr const char* kObj = "gr.amb.bufgrain~";
#else
    static constexpr bool kSpat = false;
    static constexpr const char* kObj = "gr.bufgrain~";
#endif
    static constexpr float kMinWidth = 120.0f;
    static constexpr float kMinHeight = 36.0f;
    static constexpr int kMaxCols = 2048;

    // current values: what a grain takes when the message leaves them out, and the centre of the random ones
    struct Spec {
        float pos = 0.0f;            // normalised, 0..1 (Spec only; the object keeps it in its unit)
        float dur = 80.0f;           // ms
        float rate = 1.0f;           // ratio of the reading speed
        float db = 0.0f;
        float pan = 0.0f;            // -1..1
        float azi = 0.0f, el = 0.0f, rho = 1.0f, spread = 0.0f;
        int env = 0;
        bool env_rev = false;        // envelope played backwards
        int chan = -1;               // buffer channel; -1 = mix of all
        float at = 0.0f;             // delay, ms
    };
    struct Jitter {
        float pos = 0.0f, dur = 0.0f, rate = 0.0f, db = 0.0f, pan = 0.0f, azi = 0.0f, el = 0.0f, rho = 0.0f;
        float spread = 0.0f, time = 0.0f;
    };

    // values
    Spec par;                        // par.pos is in "unit"
    Jitter jit;
    float rev_prob = 0.0f;
    float env_rev_prob = 0.0f;       // chance that a grain plays its envelope backwards
    bool unit_ms = false;
    bool sr_sync = true;
    float last_buf_sr = 0.0f;
    float density = 20.0f;           // grains per second
    bool auto_on = false;
    float scan = 0.0f;               // position advance per second, in the unit of pos (per grain)
    float rotate = 0.0f;             // degrees per second (spat)
    float level_db = 0.0f;
    bool mute = false;
    int channels = 2;                // plain
    bool split = false;              // creation only
    std::string buffer_name;

    enum DragTarget {
        DragNone = 0, DragWave = 1, DragWaveLeft = 2, DragWaveRight = 3, DragWaveRange = 4,
        DragRadar2D = 5, DragRadarRange = 6, DragOrbit3D = 7
    };
    struct ClickDetect {
        std::chrono::steady_clock::time_point last{};
        float x = -100.0f, y = -100.0f;
        bool press(float px, float py) {
            const auto now = std::chrono::steady_clock::now();
            const bool dbl = std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count() < 350 &&
                             std::abs(px - x) < 5.0f && std::abs(py - y) < 5.0f;
            last = dbl ? std::chrono::steady_clock::time_point{} : now;
            x = px;
            y = py;
            return dbl;
        }
    };
    ClickDetect clicks;
    int drag_target = DragNone;
    float drag_x0 = 0.0f, drag_y0 = 0.0f, wave_anchor = 0.0f;
    bool drag_moved = false;

#ifdef GR_SPAT_GRAIN
    enum ViewMode { ViewWave = 0, ViewRadar2D = 1, ViewRadar3D = 2, ViewWave2D = 3, ViewWave3D = 4 };
    // spatialization
    int out_mode = 0;                // 0 amb, 1 vbap, 2 dbap, 3 pair
    int order = 3;
    int ord_args = 3;                // as typed in the box (a change made later goes with the patch)
    amb::Norm norm = amb::Norm::SN3D;
    bool use_dist = true;
    float rolloff_db = 6.0f;
    gramsci::spkengine::Engine eng;
    std::string layout_name = "quad";
    bool spk_explicit = false;
    std::string initial_scene;
    gramsci::scene::Client* scene = nullptr;
    gramsci::scene::LinkSync link_sync;
    std::vector<gramsci::spk::Speaker> scene_spk;
    int view_mode = ViewWave;
    float radar_extent = 1.5f;
    bool pub_particles = true;
    size_t last_pub_particles = 0;
    gramsci::sphere::Camera cam;
    float drag_yaw0 = 0.0f, drag_pitch0 = 0.0f;
#endif

    // look
    bool show_header = true;
    bool expanded = true;
    int expanded_h = 0;
    static constexpr float kHeaderH = 17.0f;
    int expected_w = 0, expected_h = 0;
    bool dark = true;
    gramsci::Color c_bg, c_border, c_wave, c_text, c_grid, c_grain, c_head;
    gramsci::Color c_hl{245, 195, 60}, c_warn{220, 80, 80}, c_panel{36, 40, 50};
#ifdef GR_SPAT_GRAIN
    gramsci::ordbadge::Menu menu;
#endif

    // DSP
    grain::Pool pool;
    grain::BufferSource src;
    std::string dollar_zero;          // $0 of the patch, read on Pd's thread
    grain::Rng rng;
    int seed_val = 12345;
    float sr = 48000.0f;
    int block = 64;
    int dsp_outs = 0;
    std::vector<t_sample*> out_vec;
    double auto_wait = 0.0;          // samples to the next automatic grain
    double scan_acc = 0.0;           // advance of the position (normalised) and of the azimuth
    double rot_acc = 0.0;
    int last_frames = 0;
    int last_bufch = 0;
    std::atomic<int> active_n{0};
    std::atomic<uint32_t> ui_seq{0};
    std::atomic<float> ui_pos{0.0f};
    std::atomic<bool> ui_has_spat{false};
    std::atomic<float> ui_azi{0.0f}, ui_rho{1.0f};
    uint32_t ui_done = 0;

    // display (written by the audio thread, read by the drawing)
    struct Viz {
        bool on = false;
        float a = 0.0f, b = 0.0f, ph = 0.0f;
        float azi = 0.0f, el = 0.0f, rho = 1.0f, spread = 0.0f;
        float db = 0.0f, st = 0.0f, dur = 100.0f, pos = 0.0f;      // for the colour and the size in a view
    };
    std::vector<Viz> viz;
    std::vector<float> pk_min, pk_max;     // waveform, one column per pixel
    int pk_cols = 0, pk_frames = -1, pk_ch = -1;
    bool pk_dirty = true;
    int drawn_active = 0;

    t_clock* gui_clock = nullptr;
    int gui_ticks = 0;
    bool announced = false;

    ~GrBufGrain() {
        stopRenderWorker();
        src.release(this);
        if (gui_clock) clock_free(gui_clock);
#ifdef GR_SPAT_GRAIN
        link_sync.stop();
        delete scene;
#endif
    }

    // ------------------------------------------------------------------ theme
    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        if (dark) {
            c_bg = Color(30, 34, 44, 255);      c_border = Color(55, 62, 78, 255);
            c_wave = Color(111, 143, 224, 255); c_text = Color(150, 160, 180, 255);
            c_grid = Color(48, 55, 70, 180);    c_grain = Color(245, 195, 60, 255);
            c_head = Color(95, 184, 138, 255);  c_panel = Color(24, 27, 35, 255);
        } else {
            c_bg = Color(240, 242, 246, 255);   c_border = Color(195, 200, 210, 255);
            c_wave = Color(60, 95, 190, 255);   c_text = Color(80, 90, 110, 255);
            c_grid = Color(220, 225, 235, 180); c_grain = Color(230, 160, 30, 255);
            c_head = Color(58, 148, 112, 255);  c_panel = Color(228, 231, 238, 255);
        }
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;  c_border = t.border;  c_grid = t.grid;
        c_wave = t.wave;  c_text = t.text;  c_head = t.playhead;
        const auto& a = t.pause;
        const int d = std::abs(a.r - t.wave.r) + std::abs(a.g - t.wave.g) + std::abs(a.b - t.wave.b);
        c_grain = d < 60 ? t.text : a;           // the grains must stand out from the waveform
        c_hl = t.led;
        c_warn = t.rec;
        c_panel = t.surface;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        sr = std::max(1.0f, sys_getsr());
        buffer_name = p.getString("buffer buf name", p.getPositionalString(0, ""));
        if constexpr (kSpat) {
#ifdef GR_SPAT_GRAIN
            const std::string o = p.getString("out", "amb");
            out_mode = o == "vbap" ? 1 : o == "dbap" ? 2 : o == "pair" ? 3 : 0;
            order = std::clamp(static_cast<int>(p.getFloat("order", p.getPositionalFloat(1, 3.0f))), 0, amb::kMaxOrder);
            ord_args = order;
            const std::string nm = p.getString("norm", "sn3d");
            amb::parseNorm(nm.c_str(), norm);
            use_dist = p.getBool("dist", true);
            rolloff_db = std::max(0.0f, p.getFloat("rolloff", 6.0f));
            eng.rolloff_db = rolloff_db;
            eng.att_db = std::max(0.0f, p.getFloat("att", 6.0f));
            eng.blur = std::max(0.0f, p.getFloat("blur", 0.1f));
            const std::string dm = p.getString("dim", "auto");
            eng.dim = dm == "2d" ? gramsci::spkengine::Dim::Dim2D : dm == "3d" ? gramsci::spkengine::Dim::Dim3D
                                                                                  : gramsci::spkengine::Dim::Auto;
            {
                std::string lay = p.getString("layout", "");
                if (lay.empty() && p.has("layout")) lay = numberText(p.getFloat("layout", 0.0f));    // 5.1, 7.1
                if (lay.empty()) lay = "quad";
                if (out_mode > 0) {
                    namespace sk = gramsci::spkengine;
                    eng.law = out_mode == 1 ? sk::Law::Vbap : out_mode == 2 ? sk::Law::Dbap : sk::Law::Pair;
                }
                setLayout(lay, p.has("layout"));
                // @ring n [offset [el]] and @speakers az el ...: the same as the messages, and they replace @layout
                for (const char* key : {"ring", "speakers"}) {
                    const std::vector<float> values = p.getFloatList(key);
                    if (values.empty()) continue;
                    std::vector<t_atom> atoms(values.size());
                    for (size_t i = 0; i < values.size(); ++i) SETFLOAT(&atoms[i], values[i]);
                    setSpatParam(key, static_cast<int>(atoms.size()), atoms.data());
                }
            }
            initial_scene = p.getString("scene", "");
            view_mode = parseViewModeName(p.getString("view", "wave"), ViewWave);
            radar_extent = std::clamp(p.getFloat("extent", 1.5f), 0.5f, 20.0f);
            pub_particles = p.getBool("particles", true);
            const std::string v3 = p.getString("view3d", "3d");
            if (v3 == "top") cam.setPreset(gramsci::sphere::ViewPreset::Top);
            else if (v3 == "front") cam.setPreset(gramsci::sphere::ViewPreset::Front);
            else if (v3 == "side") cam.setPreset(gramsci::sphere::ViewPreset::Side);
            else cam.setPreset(gramsci::sphere::ViewPreset::View3D);
#endif
        } else {
            channels = std::clamp(static_cast<int>(p.getFloat("channels", p.getPositionalFloat(1, 2.0f))), 1, grain::kMaxOut);
        }
        split = p.getBool("split", false);
        pool.init();
        pool.limit = std::clamp(static_cast<int>(p.getFloat("voices", 32.0f)), 1, grain::kMaxVoices);
        pool.steal = p.getBool("steal", false);
        pool.loop = p.getBool("loop", false);
        pool.interp = std::clamp(static_cast<int>(p.getFloat("interp", 2.0f)), 0, 2);
        sr_sync = p.getBool("srcomp srsync", true);
        const float asr = std::max(0.0f, p.getFloat("sr", 0.0f));
        if (asr > 0.0f) src.setArraySr(asr, this);
        unit_ms = p.getString("unit", "norm") == "ms";
        par.pos = p.getFloat("pos", 0.0f);
        par.dur = std::clamp(p.getFloat("dur", 80.0f), 1.0f, 60000.0f);
        par.rate = p.getFloat("rate", 1.0f);
        par.db = p.getFloat("db", 0.0f);
        par.pan = std::clamp(p.getFloat("pan", 0.0f), -1.0f, 1.0f);
        par.azi = p.getFloat("azi", 0.0f);
        par.el = std::clamp(p.getFloat("el", 0.0f), -90.0f, 90.0f);
        par.rho = std::max(0.0f, p.getFloat("rho", 1.0f));
        par.spread = std::clamp(p.getFloat("spread", 0.0f), 0.0f, 1.0f);
        par.chan = std::clamp(static_cast<int>(p.getFloat("chan", -1.0f)), -1, grain::kMaxBufCh - 1);
        {
            const int e = grain::envFromName(p.getString("env", "hann"));
            par.env = e >= 0 ? e : 0;
        }
        jit.pos = p.getFloat("jpos", 0.0f);   jit.dur = p.getFloat("jdur", 0.0f);
        jit.rate = p.getFloat("jrate", 0.0f); jit.db = p.getFloat("jdb", 0.0f);
        jit.pan = p.getFloat("jpan", 0.0f);   jit.azi = p.getFloat("jazi", 0.0f);
        jit.el = p.getFloat("jel", 0.0f);     jit.rho = p.getFloat("jrho", 0.0f);
        jit.spread = std::clamp(p.getFloat("jspread", 0.0f), 0.0f, 1.0f);
        jit.time = std::clamp(p.getFloat("jtime", 0.0f), 0.0f, 1.0f);
        rev_prob = std::clamp(p.getFloat("rev revprob reverse",
                                         p.getBool("bidir mirror ratebidir", false) ? 0.5f : 0.0f),
                              0.0f, 1.0f);
        env_rev_prob = std::clamp(p.getFloat("envrev", p.getBool("envbidir", false) ? 0.5f : 0.0f), 0.0f, 1.0f);
        auto applyAttr = [&](const char* name) {
            if (!p.has(name)) return;
            const auto vals = p.getValues(name);
            if (vals.empty()) return;
            std::vector<t_atom> av(vals.size());
            for (size_t k = 0; k < vals.size(); ++k) {
                if (vals[k].is_symbol) SETSYMBOL(&av[k], gensym(vals[k].s.c_str()));
                else SETFLOAT(&av[k], vals[k].f);
            }
            setParam(name, static_cast<int>(av.size()), av.data());
        };
        for (const char* name : {"rpos", "rdur", "rrate", "rst", "rdb", "pos", "posmin", "minpos", "posmax", "maxpos", "posrange",
                                 "dur", "durmin", "mindur", "durmax", "maxdur", "durrange",
                                 "rate", "ratemin", "minrate", "ratemax", "maxrate", "raterange",
                                 "st", "stmin", "minst", "stmax", "maxst", "strange", "pitch",
                                 "db", "dbmin", "mindb", "dbmax", "maxdb", "dbrange"}) {
            applyAttr(name);
        }
        if constexpr (!kSpat) {
            for (const char* name : {"rpan", "pan", "panmin", "minpan", "panmax", "maxpan", "panrange"}) applyAttr(name);
        } else {
            for (const char* name : {"razi", "rel", "rrho", "rspread", "azi", "azimin", "minazi", "azimax", "maxazi", "azirange",
                                     "el", "elmin", "minel", "elmax", "maxel", "elrange",
                                     "rho", "rhomin", "minrho", "rhomax", "maxrho", "rhorange",
                                     "spread", "spreadmin", "minspread", "spreadmax", "maxspread", "spreadrange"}) {
                applyAttr(name);
            }
        }
        density = std::max(0.01f, p.getFloat("density", 20.0f));
        auto_on = p.getBool("auto", false);
        scan = p.getFloat("scan", 0.0f);
        rotate = p.getFloat("rotate", 0.0f);
        level_db = p.getFloat("gain", 0.0f);
        mute = p.getBool("mute", false);
        seed_val = std::clamp(static_cast<int>(p.getFloat("seed", 12345.0f)), 1, 1000000);
        rng.seed(static_cast<uint32_t>(seed_val));
        show_header = p.getBool("header showheader", true);
        setGuiFps(std::clamp(p.getFloat("guifps fps", 20.0f), 1.0f, 120.0f));

        setTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);

        // a (multichannel) signal outlet or one per channel, then the control outlet
        createDspOutlets(split ? std::min(outputsWanted(), grain::kMaxOut) : 1, 1);
        hdr.inlets = 1;
        expanded = !p.getBool("collapsed", false);
        expanded_h = std::max(height(), static_cast<int>(kMinHeight));
        if (!expanded && show_header) setSize(width(), static_cast<int>(kHeaderH));
        setResizable(true, static_cast<int>(kMinWidth), static_cast<int>(kHeaderH), false);
        sizeTo(p.getFloat("width w", 280.0f), p.getFloat("height h", 80.0f));
        viz.assign(static_cast<size_t>(pool.capacity()), Viz());

        dollar_zero = readDollarZero();
        if (!buffer_name.empty()) src.resolve(buffer_name, dollar_zero, this);
        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrBufGrain::onGuiTick));
        clock_delay(gui_clock, 1000.0 / static_cast<double>(guiFps()));
#ifdef GR_SPAT_GRAIN
        initScene();
        if (scene && hdr.outlets >= 1)
            link_sync.start(&hdr.pd, canvas(), hdr.outlets - 1, hdr.out[hdr.outlets - 1], scene);
#endif
    }

    // -------------------------------------------------------------------- DSP
    int outputsWanted() const {
        if constexpr (kSpat) {
#ifdef GR_SPAT_GRAIN
            return out_mode == 0 ? amb::channelsForOrder(order) : std::clamp(eng.outputs, 1, grain::kMaxOut);
#endif
        }
        return channels;
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0f;
        block = sp[0]->s_n;
        const int signal_outlets = hdr.sigoutlets;
        dsp_outs = split ? signal_outlets : outputsWanted();
        out_vec.assign(static_cast<size_t>(dsp_outs), nullptr);
        if (split) {
            for (int k = 0; k < signal_outlets; ++k) {
                signal_setmultiout(&sp[1 + k], 1);
                out_vec[static_cast<size_t>(k)] = sp[1 + k]->s_vec;
            }
        } else {
            signal_setmultiout(&sp[1], dsp_outs);
            for (int k = 0; k < dsp_outs; ++k) out_vec[static_cast<size_t>(k)] = sp[1]->s_vec + k * block;
        }
        pool.prepare(block);
        if (!buffer_name.empty()) refreshBuffer();
        auto_wait = 0.0;
        dsp_add(&GrBufGrain::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrBufGrain*>(w[1])->perform();
        return w + 2;
    }

    // The rate varies around its centre by +-jrate semitones (log scale), so [rate c] + [jrate j] and
    // [rrate lo hi] are the same thing: lo = c / 2^(j/12), hi = c * 2^(j/12)
    void rateBounds(float& lo, float& hi) const {
        const float f = std::pow(2.0f, jit.rate / 12.0f);
        lo = par.rate / f;
        hi = par.rate * f;
        if (lo > hi) std::swap(lo, hi);
    }

    static void setLinearRange(float& center, float& margin, float a, float b, float loLim, float hiLim) {
        float lo = std::clamp(a, loLim, hiLim);
        float hi = std::clamp(b, loLim, hiLim);
        if (lo > hi) std::swap(lo, hi);
        center = 0.5f * (lo + hi);
        margin = 0.5f * (hi - lo);
    }

    static void setLinearBound(float& center, float& margin, bool isMax, float v, float loLim, float hiLim) {
        float lo = std::clamp(center - margin, loLim, hiLim);
        float hi = std::clamp(center + margin, loLim, hiLim);
        const float cv = std::clamp(v, loLim, hiLim);
        if (isMax) { hi = cv; if (hi < lo) lo = hi; }
        else       { lo = cv; if (lo > hi) hi = lo; }
        center = 0.5f * (lo + hi);
        margin = 0.5f * (hi - lo);
    }

    void setDurRange(float a, float b) {
        float lo = std::clamp(a, 1.0f, 60000.0f), hi = std::clamp(b, 1.0f, 60000.0f);
        if (lo > hi) std::swap(lo, hi);
        par.dur = 0.5f * (lo + hi);
        jit.dur = (lo + hi) > 0.0f ? std::clamp((hi - lo) / (lo + hi), 0.0f, 1.0f) : 0.0f;
    }

    void setDurBound(bool isMax, float v) {
        float lo = std::clamp(par.dur * (1.0f - jit.dur), 1.0f, 60000.0f);
        float hi = std::clamp(par.dur * (1.0f + jit.dur), 1.0f, 60000.0f);
        const float cv = std::clamp(v, 1.0f, 60000.0f);
        if (isMax) { hi = cv; if (hi < lo) lo = hi; }
        else       { lo = cv; if (lo > hi) hi = lo; }
        par.dur = 0.5f * (lo + hi);
        jit.dur = (lo + hi) > 0.0f ? std::clamp((hi - lo) / (lo + hi), 0.0f, 1.0f) : 0.0f;
    }

    // [rrate lo hi]: uniform in semitones between lo and hi (both of the same sign: use rev to mix directions)
    void setRateRange(float a, float b) {
        float lo = std::clamp(a, -64.0f, 64.0f), hi = std::clamp(b, -64.0f, 64.0f);
        if (lo > hi) std::swap(lo, hi);
        if (lo * hi <= 0.0f) {
            pd_error(&hdr.pd, "%s: a rate range cannot include 0 (use rev to mix forward and backward grains)", kObj);
            return;
        }
        const bool neg = hi < 0.0f;
        const float m = std::min(std::abs(lo), std::abs(hi)), M = std::max(std::abs(lo), std::abs(hi));
        par.rate = (neg ? -1.0f : 1.0f) * std::sqrt(m * M);
        jit.rate = std::clamp(6.0f * std::log2(M / m), 0.0f, 120.0f);
    }

    void setRateBound(bool isMax, float v) {
        float lo, hi;
        rateBounds(lo, hi);
        const float cv = std::clamp(v, -64.0f, 64.0f);
        if (isMax) { hi = cv; if (hi < lo) lo = hi; }
        else       { lo = cv; if (lo > hi) hi = lo; }
        setRateRange(lo, hi);
    }

    void setStRange(float a, float b) {
        float lo = std::clamp(a, -120.0f, 120.0f), hi = std::clamp(b, -120.0f, 120.0f);
        if (lo > hi) std::swap(lo, hi);
        par.rate = std::pow(2.0f, 0.5f * (lo + hi) / 12.0f);
        jit.rate = 0.5f * (hi - lo);
    }

    void setStBound(bool isMax, float v) {
        const float c = 12.0f * std::log2(std::max(1e-4f, std::abs(par.rate)));
        float lo = c - jit.rate, hi = c + jit.rate;
        const float cv = std::clamp(v, -120.0f, 120.0f);
        if (isMax) { hi = cv; if (hi < lo) lo = hi; }
        else       { lo = cv; if (lo > hi) hi = lo; }
        setStRange(lo, hi);
    }

    // random values around the current ones
    Spec randomized() {
        Spec s = currentSpec();
        const float toNorm = unitToNorm();
        s.pos += (jit.pos * rng.bi()) * toNorm + static_cast<float>(scan_acc);
        s.dur = std::max(1.0f, s.dur * (1.0f + jit.dur * rng.bi()));
        s.rate *= std::pow(2.0f, jit.rate * rng.bi() / 12.0f);
        if (rev_prob > 0.0f && (rev_prob >= 1.0f || rng.uni() < rev_prob)) s.rate = -s.rate;
        if (env_rev_prob > 0.0f && (env_rev_prob >= 1.0f || rng.uni() < env_rev_prob)) s.env_rev = !s.env_rev;
        s.db += jit.db * rng.bi();
        s.pan = std::clamp(s.pan + jit.pan * rng.bi(), -1.0f, 1.0f);
        s.azi += jit.azi * rng.bi() + static_cast<float>(rot_acc);
        s.el = std::clamp(s.el + jit.el * rng.bi(), -90.0f, 90.0f);
        s.rho = std::max(0.0f, s.rho + jit.rho * rng.bi());
        s.spread = std::clamp(s.spread + jit.spread * rng.bi(), 0.0f, 1.0f);
        return s;
    }

    // the values as they are now, position normalised
    Spec currentSpec() const {
        Spec s = par;
        s.pos = par.pos * unitToNorm();
        return s;
    }

    float effectiveSr() const {
        return (sr_sync && last_buf_sr > 0.0f) ? last_buf_sr : sr;
    }

    double srRatio(const grain::BufferView& bv) const {
        return (sr_sync && bv.sr > 0.0f && sr > 0.0f) ? (static_cast<double>(bv.sr) / static_cast<double>(sr)) : 1.0;
    }

    float unitToNorm() const {
        if (!unit_ms) return 1.0f;
        return last_frames > 1 ? 0.001f * effectiveSr() / static_cast<float>(last_frames - 1) : 0.0f;
    }

    float normToUnit(float n) const {
        return unit_ms ? (last_frames > 1 ? n * static_cast<float>(last_frames - 1) / (0.001f * effectiveSr()) : 0.0f) : n;
    }

    float effectiveNormPos() const {
        const float raw = par.pos * unitToNorm() + static_cast<float>(scan_acc);
        if (pool.loop || scan != 0.0f) return raw - std::floor(raw);
        return std::clamp(raw, 0.0f, 1.0f);
    }

    void perform() {
        const int n = block;
        for (t_sample* v : out_vec) std::fill(v, v + n, 0.0f);
        grain::BufferView bv;
        const bool have = src.view(bv);
        if (have) {
            last_frames = bv.frames;
            last_bufch = bv.nch;
            last_buf_sr = bv.sr;
        }
        if (have) {
            const uint32_t seq = ui_seq.load(std::memory_order_acquire);
            if (seq != ui_done) {                     // a click on the display
                ui_done = seq;
                Spec s = randomized();
                if (ui_has_spat.exchange(false, std::memory_order_acquire)) {
                    s.azi = ui_azi.load(std::memory_order_relaxed);
                    s.rho = ui_rho.load(std::memory_order_relaxed);
                } else {
                    s.pos = ui_pos.load(std::memory_order_relaxed);
                }
                start(s, 0, bv);
            }
            if (auto_on) autoGrains(n, bv);
        }
        pool.render(out_vec.data(), dsp_outs, n, bv, mute ? 0.0f : std::pow(10.0f, level_db * 0.05f));

        int act = 0;
        for (int i = 0; i < pool.capacity(); ++i) {
            const grain::Grain& g = pool.at(i);
            Viz& v = viz[static_cast<size_t>(i)];
            v.on = g.on && g.delay == 0;
            if (g.releasing) v.on = false;
            if (v.on) {
                ++act;
                v.a = static_cast<float>(g.start_norm);
                v.b = static_cast<float>(g.start_norm + g.span_norm);
                v.ph = g.len > 0 ? static_cast<float>(g.age) / static_cast<float>(g.len) : 0.0f;
                v.azi = g.azi;
                v.el = g.el;
                v.rho = g.rho;
                v.spread = g.spread;
                v.db = 20.0f * std::log10(std::max(g.gain, 1e-6f));
                const double r = std::abs(g.inc) / srRatio(bv);
                v.st = r > 1e-6 ? static_cast<float>(12.0 * std::log2(r)) : -120.0f;
                v.dur = 1000.0f * static_cast<float>(g.len) / std::max(1.0f, sr);
                v.pos = static_cast<float>(std::clamp(g.start_norm, 0.0, 1.0));
            }
        }
        active_n.store(act, std::memory_order_relaxed);
        if (const int slot = src.slot(); slot >= 0 && have) {      // the display of a [gr.buf~] shows the newest grain
            if (auto node = src.node()) {
                const grain::Grain* newest = nullptr;
                for (int i = 0; i < pool.capacity(); ++i) {
                    const grain::Grain& g = pool.at(i);
                    if (g.on && !g.releasing && (!newest || g.id > newest->id)) newest = &g;
                }
                const float pos = newest ? static_cast<float>(newest->pos / static_cast<double>(std::max(1, bv.frames))) : 0.0f;
                node->setReader(slot, std::clamp(pos, 0.0f, 1.0f),
                                newest ? gramsci::buffer::ReaderPlaying : gramsci::buffer::ReaderIdle);
            }
        }
    }

    void autoGrains(int n, const grain::BufferView& bv) {
        const double period = static_cast<double>(sr) / static_cast<double>(std::max(0.01f, density));
        while (auto_wait < static_cast<double>(n)) {
            const int at = std::max(0, static_cast<int>(auto_wait));
            start(randomized(), at, bv);
            const double interval = std::max(1.0, period * (1.0 + static_cast<double>(jit.time * rng.bi())));
            auto_wait += interval;
            const double secs = interval / static_cast<double>(sr);
            scan_acc += static_cast<double>(scan * unitToNorm()) * secs;
            scan_acc -= std::floor(scan_acc);
            rot_acc = std::fmod(rot_acc + static_cast<double>(rotate) * secs, 360.0);
        }
        auto_wait -= static_cast<double>(n);
    }

    // Starts one grain; false when it was dropped
    bool start(const Spec& s, int delay, const grain::BufferView& bv) {
        if (bv.nch <= 0 || bv.frames < 2) return false;
        grain::Grain* g = pool.alloc();
        if (!g) return false;
        const double N = static_cast<double>(bv.frames);
        double pn = static_cast<double>(s.pos);
        if (!std::isfinite(pn)) pn = 0.0;
        pn = pool.loop ? pn - std::floor(pn) : std::clamp(pn, 0.0, 1.0);
        const double rate = std::isfinite(s.rate) ? std::clamp(static_cast<double>(s.rate), -64.0, 64.0) : 1.0;
        const double inc = rate * srRatio(bv);
        g->pos = pn * (N - 1.0);
        g->inc = inc;
        g->len = std::max(2, static_cast<int>(std::lround(static_cast<double>(s.dur) * 0.001 * static_cast<double>(sr))));
        g->env = std::clamp(s.env, 0, grain::kEnvCount - 1);
        g->env_pos = 0.0f;
        g->env_rev = s.env_rev;
        g->env_inc = static_cast<float>(grain::kEnvSize) / static_cast<float>(g->len);
        g->chan = s.chan;
        g->gain = std::pow(10.0f, s.db * 0.05f);
        g->delay = delay + std::max(0, static_cast<int>(s.at * 0.001f * sr));
        g->start_norm = g->pos / N;
        g->span_norm = static_cast<double>(g->len) * inc / N;
        g->azi = s.azi;
        g->el = s.el;
        g->rho = s.rho;
        g->spread = s.spread;
        setCoefs(*g, s);
        return true;
    }

    void setCoefs(grain::Grain& g, const Spec& s) {
        if constexpr (kSpat) {
#ifdef GR_SPAT_GRAIN
            if (out_mode == 0) {
                float c[amb::kMaxChannels];
                amb::evalSourceCoeffs(order, norm, use_dist, rolloff_db, 1.0f, s.azi, s.el, s.rho, c);
                grain::denseCoefs(g, c, nullptr, amb::channelsForOrder(order), amb::channelsForOrder(order));
            } else {
                float c[gramsci::panlaw::kMaxSpeakers] = {};
                eng.gains(gramsci::spk::wrap180(s.azi), s.el, s.rho, s.spread, c);
                grain::denseCoefs(g, c, eng.spk_ch.data(), eng.real_count, grain::kMaxOut);
            }
            return;
#endif
        }
        grain::panCoefs(g, s.pan, channels);
    }

    // a grain from the message thread
    void trigger(const Spec& s) {
        grain::BufferView bv;
        if (!src.view(bv)) {
            if (!buffer_name.empty() && src.channels() == 0) refreshBuffer();
            if (!src.view(bv)) return;
        }
        last_frames = bv.frames;
        last_buf_sr = bv.sr;
        start(s, 0, bv);
    }

    // ---------------------------------------------------------------- buffer
    void refreshBuffer() {
        const bool found = buffer_name.empty() ? false : src.resolve(buffer_name, dollar_zero, this);
        grain::BufferView bv;
        if (found && src.view(bv)) {
            last_frames = bv.frames;
            last_bufch = bv.nch;
            last_buf_sr = bv.sr;
        } else {
            last_frames = last_bufch = 0;
            last_buf_sr = 0.0f;
        }
        pk_dirty = true;
        announced = false;
        repaint(gramsci::LAYER_ALL);
        clock_delay(gui_clock, 0.0);          // reports it from the clock, never from inside a message
    }

    void setExpanded(bool exp) {
        if (!show_header) exp = true;
        if (expanded == exp) return;
        if (!exp) expanded_h = std::max(height(), static_cast<int>(kMinHeight));
        expanded = exp;
        setSize(width(), exp ? std::max(expanded_h, static_cast<int>(kMinHeight)) : static_cast<int>(kHeaderH));
        repaint(gramsci::LAYER_ALL);
    }

    float headerH() const { return (!expanded || (show_header && height() >= 48)) ? kHeaderH : 0.0f; }

    std::string voiceCountText() const {
        return std::to_string(drawn_active) + "/" + std::to_string(pool.limit);
    }

    // ------------------------------------------------------------------ drawing
    float wavePaneW() const {
#ifdef GR_SPAT_GRAIN
        if (view_mode == ViewWave2D || view_mode == ViewWave3D)
            return std::max(40.0f, std::floor(static_cast<float>(width()) * 0.56f));
#endif
        return static_cast<float>(width());
    }

    int waveWidth() const { return std::clamp(static_cast<int>(std::floor(wavePaneW())), 1, kMaxCols); }

    void recomputePeaks() {
        pk_dirty = false;
        const int w = waveWidth();
        pk_cols = w;
        pk_min.assign(static_cast<size_t>(w), 0.0f);
        pk_max.assign(static_cast<size_t>(w), 0.0f);
        grain::BufferView bv;
        if (!src.view(bv)) {
            pk_frames = -1;
            return;
        }
        pk_frames = bv.frames;
        pk_ch = bv.nch;
        for (int x = 0; x < w; ++x) {
            const int64_t a = static_cast<int64_t>(bv.frames) * x / w;
            const int64_t b = std::max<int64_t>(a + 1, static_cast<int64_t>(bv.frames) * (x + 1) / w);
            const int64_t step = std::max<int64_t>(1, (b - a) / 256);
            float lo = 1e9f, hi = -1e9f;
            for (int c = 0; c < bv.nch; ++c)
                for (int64_t i = a; i < b && i < bv.frames; i += step) {
                    const float v = bv.vec[c][i].w_float;
                    lo = std::min(lo, v);
                    hi = std::max(hi, v);
                }
            if (lo > hi) lo = hi = 0.0f;
            pk_min[static_cast<size_t>(x)] = lo;
            pk_max[static_cast<size_t>(x)] = hi;
        }
    }

    void drawWaveform(gramsci::Graphics& g, float rx, float ry, float rw, float rh, bool drawCount) {
        const float top = ry + 2.0f, bot = ry + rh - 2.0f;
        const float mid = (top + bot) * 0.5f, half = (bot - top) * 0.5f - 1.0f;
        g.setColor(c_grid);
        g.drawLine(rx + 2.0f, mid, rx + rw - 2.0f, mid, 1.0f);
        const bool haveWave = pk_frames > 0 && pk_cols > 0;
        if (haveWave) {
            g.setColor(c_wave);
            const float sx = (rw - 4.0f) / static_cast<float>(pk_cols);
            for (int x = 0; x < pk_cols; ++x) {
                const float lo = pk_min[static_cast<size_t>(x)], hi = pk_max[static_cast<size_t>(x)];
                const float y0 = mid - std::clamp(hi, -1.0f, 1.0f) * half;
                const float y1 = mid - std::clamp(lo, -1.0f, 1.0f) * half;
                g.drawLine(rx + 2.0f + x * sx, y0, rx + 2.0f + x * sx, std::max(y1, y0 + 1.0f), 1.0f);
            }
        } else {
            const std::string t = buffer_name.empty() ? "no buffer: send [buffer <name>(" : "no array \"" + buffer_name + "\"";
            g.setColor(c_text.withAlpha(0.8f));
            drawTextCY(g, t, rx + 8.0f, mid, std::max(10.0f, rw - 12.0f), 9.0f);
        }
        // the grains: a band over the part they read, brighter where the envelope is high
        const float ux = rx + 2.0f, uw = std::max(1.0f, rw - 4.0f);
        for (const Viz& v : viz) {
            if (!v.on) continue;
            const float env = std::sin(3.14159265f * std::clamp(v.ph, 0.0f, 1.0f));
            const float a = std::clamp(std::min(v.a, v.b), 0.0f, 1.0f);
            const float b = std::clamp(std::max(v.a, v.b), 0.0f, 1.0f);
            const float x0 = ux + a * uw, ww = std::max(1.5f, (b - a) * uw);
            g.setColor(c_grain.withAlpha(0.12f + 0.38f * env));
            g.fillRect(x0, top, ww, bot - top);
        }
        // the position that the next grains take, and its random range
        if (haveWave) {
            const float pn = effectiveNormPos();
            const float jr = std::clamp(jit.pos * unitToNorm(), 0.0f, 1.0f);
            if (jr > 0.001f) {
                const float a = std::clamp(pn - jr, 0.0f, 1.0f), b = std::clamp(pn + jr, 0.0f, 1.0f);
                const float xa = ux + a * uw, xb = ux + b * uw;
                g.setColor(c_head.withAlpha(0.16f));
                g.fillRect(xa, top, std::max(1.0f, xb - xa), bot - top);
                g.setColor(c_head.withAlpha(0.68f));
                g.drawLine(xa, top, xa, bot, 1.0f);
                g.drawLine(xb, top, xb, bot, 1.0f);
                g.drawLine(xa, top, std::min(xb, xa + 5.0f), top, 1.5f);
                g.drawLine(xa, bot, std::min(xb, xa + 5.0f), bot, 1.5f);
                g.drawLine(std::max(xa, xb - 5.0f), top, xb, top, 1.5f);
                g.drawLine(std::max(xa, xb - 5.0f), bot, xb, bot, 1.5f);
            }
            const float xp = ux + pn * uw;
            g.setColor(c_head);
            g.drawLine(xp, top, xp, bot, 1.8f);
        }
        if (drawCount) {
            const std::string info = std::to_string(drawn_active) + "/" + std::to_string(pool.limit);
            const float iw = textWidth(info, 8.5f);
            g.setColor(c_text.withAlpha(0.85f));
            drawTextCY(g, info, rx + rw - 6.0f - iw, top + 8.0f, iw + 4.0f, 8.5f);
        }
    }

#ifdef GR_SPAT_GRAIN
    static int parseViewModeName(const std::string& v, int fallback) {
        if (v == "wave") return ViewWave;
        if (v == "radar2d" || v == "2d") return ViewRadar2D;
        if (v == "radar3d" || v == "3d") return ViewRadar3D;
        if (v == "wave+2d" || v == "both") return ViewWave2D;
        if (v == "wave+3d") return ViewWave3D;
        return fallback;
    }

    gramsci::plane::Style radarStyle() const {
        gramsci::plane::Style st;
        st.dark = dark;
        st.bg = c_bg;
        st.header = c_bg;
        st.border = c_border;
        st.grid = c_grid;
        st.point = c_grain;
        st.onPoint = gramsci::theme::contrastInk(c_grain);
        st.hl = c_head;
        st.text = c_text;
        st.showHeader = false;
        st.showBar = false;
        return st;
    }

    gramsci::plane::Layout radarLayout(float rx, float ry, float rw, float rh) const {
        gramsci::plane::Layout L;
        L.headerH = 0.0f;
        L.barH = 0.0f;
        L.barY = ry + rh;
        L.side = std::max(10.0f, std::min(rw - 8.0f, rh - 8.0f));
        L.px = rx + (rw - L.side) * 0.5f;
        L.py = ry + (rh - L.side) * 0.5f;
        L.x0 = -radar_extent;
        L.y0 = -radar_extent;
        L.span = 2.0f * radar_extent;
        return L;
    }

    void drawRadar2D(gramsci::Graphics& g, float rx, float ry, float rw, float rh) {
        const gramsci::plane::Style rst = radarStyle();
        const gramsci::plane::Layout L = radarLayout(rx, ry, rw, rh);
        const float step = radar_extent > 4.0f ? std::ceil(radar_extent / 3.0f) : (radar_extent > 2.0f ? 1.0f : 0.5f);
        gramsci::plane::gridPolar(g, L, rst, step, 45);
        if (std::abs(std::fmod(1.0f, step)) > 1e-3f && L.scale() <= L.side * 0.5f + 0.5f) {
            const float r1 = L.scale();
            g.setColor(c_text.withAlpha(0.32f));
            g.strokeEllipse(L.sx(0.0f) - r1, L.sy(0.0f) - r1, 2.0f * r1, 2.0f * r1, 1.0f);
        }
        // Listener head
        {
            const float cx = L.sx(0.0f), cy = L.sy(0.0f), k = std::clamp(L.scale() / 24.0f, 0.45f, 0.9f);
            g.setColor(c_text.withAlpha(0.55f));
            g.strokeEllipse(cx - 4.0f * k, cy - 4.0f * k, 8.0f * k, 8.0f * k, 1.0f);
            g.drawLine(cx - 2.5f * k, cy - 4.0f * k, cx, cy - 7.5f * k, 1.0f);
            g.drawLine(cx, cy - 7.5f * k, cx + 2.5f * k, cy - 4.0f * k, 1.0f);
        }
        // Loudspeakers (when not pure Ambisonics or when scene/layout has speakers)
        const float srPx = std::clamp(L.scale() * 0.12f, 2.5f, 5.0f);
        for (const auto& sp : eng.speakers) {
            if (sp.imaginary) continue;
            const auto w = gramsci::spk::toWorld(sp.az, sp.el, sp.r);
            const float sx = L.sx(w.x), sy = L.sy(w.y);
            g.setColor(c_bg);
            g.fillRoundedRect(sx - srPx, sy - srPx, 2.0f * srPx, 2.0f * srPx, 1.5f);
            g.setColor(c_text.withAlpha(0.65f));
            g.strokeRoundedRect(sx - srPx, sy - srPx, 2.0f * srPx, 2.0f * srPx, 1.5f, 1.0f);
        }
        // Active grains
        for (const Viz& v : viz) {
            if (!v.on) continue;
            const float env = std::sin(3.14159265f * std::clamp(v.ph, 0.0f, 1.0f));
            const auto w = gramsci::spk::toWorld(v.azi, v.el, v.rho);
            const float gx = L.sx(w.x), gy = L.sy(w.y);
            if (v.spread > 0.02f) {
                const float spr = std::max(3.0f, v.spread * L.scale() * 0.45f);
                g.setColor(c_grain.withAlpha(0.10f + 0.16f * env));
                g.strokeEllipse(gx - spr, gy - spr, 2.0f * spr, 2.0f * spr, 0.8f);
            }
            const float rad = 2.0f + 2.5f * env;
            g.setColor(c_grain.withAlpha(0.25f + 0.70f * env));
            g.fillEllipse(gx - rad, gy - rad, 2.0f * rad, 2.0f * rad);
        }
        // Current target direction and angular/radial scatter guide
        {
            const float effAzi = par.azi + static_cast<float>(rot_acc);
            if (jit.azi > 0.5f || jit.rho > 0.01f) {
                const float rIn = std::max(0.0f, par.rho - jit.rho);
                const float rOut = par.rho + jit.rho;
                const float span = std::min(180.0f, jit.azi);
                const int segs = 24;
                g.setColor(c_head.withAlpha(0.32f));
                auto arcPoly = [&](float rr) {
                    if (rr <= 1e-4f || span <= 0.1f) return;
                    for (int k = 0; k < segs; ++k) {
                        const float a0 = effAzi - span + (2.0f * span * k) / segs;
                        const float a1 = effAzi - span + (2.0f * span * (k + 1)) / segs;
                        const auto p0 = gramsci::spk::toWorld(a0, par.el, rr);
                        const auto p1 = gramsci::spk::toWorld(a1, par.el, rr);
                        g.drawLine(L.sx(p0.x), L.sy(p0.y), L.sx(p1.x), L.sy(p1.y), 1.0f);
                    }
                };
                if (span > 0.5f && span < 179.5f) {
                    for (float sign : {-1.0f, 1.0f}) {
                        const auto q0 = gramsci::spk::toWorld(effAzi + sign * span, par.el, rIn);
                        const auto q1 = gramsci::spk::toWorld(effAzi + sign * span, par.el, std::max(rOut, 0.05f));
                        g.drawLine(L.sx(q0.x), L.sy(q0.y), L.sx(q1.x), L.sy(q1.y), 1.0f);
                    }
                    arcPoly(rIn);
                    arcPoly(rOut);
                } else if (span >= 179.5f) {
                    for (float rr : {rIn, rOut}) {
                        if (rr <= 1e-4f) continue;
                        const float pr = rr * L.scale();
                        g.strokeEllipse(L.sx(0.0f) - pr, L.sy(0.0f) - pr, 2.0f * pr, 2.0f * pr, 1.0f);
                    }
                } else {
                    const auto q0 = gramsci::spk::toWorld(effAzi, par.el, rIn);
                    const auto q1 = gramsci::spk::toWorld(effAzi, par.el, rOut);
                    g.drawLine(L.sx(q0.x), L.sy(q0.y), L.sx(q1.x), L.sy(q1.y), 1.2f);
                }
            }
            const auto w = gramsci::spk::toWorld(effAzi, par.el, par.rho);
            const float tx = L.sx(w.x), ty = L.sy(w.y);
            g.setColor(c_head.withAlpha(0.9f));
            g.strokeEllipse(tx - 4.0f, ty - 4.0f, 8.0f, 8.0f, 1.2f);
            g.drawLine(tx - 6.0f, ty, tx + 6.0f, ty, 1.0f);
            g.drawLine(tx, ty - 6.0f, tx, ty + 6.0f, 1.0f);
        }
    }

    void drawRadar3D(gramsci::Graphics& g, float rx, float ry, float rw, float rh) {
        const gramsci::plane::Style rst = radarStyle();
        const gramsci::plane::Layout L = radarLayout(rx, ry, rw, rh);
        const gramsci::sphere::SphereGeom sg = gramsci::sphere::makeGeom(L, radar_extent);
        gramsci::sphere::drawSphereGrid(g, cam, sg, rst, false);
        const gramsci::sphere::Proj centerPr = cam.project(0.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        struct Item { int kind; float camZ; float env; gramsci::sphere::Vec3f w; gramsci::sphere::Proj pr; };
        std::vector<Item> items;
        items.reserve(eng.speakers.size() + viz.size() + 2);
        items.push_back({0, centerPr.camZ, 1.0f, {}, centerPr});
        for (const auto& sp : eng.speakers) {
            if (sp.imaginary) continue;
            const auto w = gramsci::spk::toWorld(sp.az, sp.el, sp.r);
            const auto pr = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            items.push_back({1, pr.camZ, 1.0f, w, pr});
        }
        for (const Viz& v : viz) {
            if (!v.on) continue;
            const float env = std::sin(3.14159265f * std::clamp(v.ph, 0.0f, 1.0f));
            const auto w = gramsci::spk::toWorld(v.azi, v.el, v.rho);
            const auto pr = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            items.push_back({2, pr.camZ + 1e-4f, env, w, pr});
        }
        {
            const auto w = gramsci::spk::toWorld(par.azi + static_cast<float>(rot_acc), par.el, par.rho);
            const auto pr = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            items.push_back({3, pr.camZ + 2e-4f, 1.0f, w, pr});
        }
        std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.camZ < b.camZ; });
        for (const auto& it : items) {
            if (it.kind == 0) {
                gramsci::sphere::drawListenerHead(g, cam, sg, rst);
            } else if (it.kind == 1) {
                const float alpha = 0.45f + 0.55f * it.pr.depth;
                const float bw = 3.6f * (0.8f + 0.25f * it.pr.depth);
                g.setColor(c_bg);
                g.fillRoundedRect(it.pr.sx - bw, it.pr.sy - bw, 2.0f * bw, 2.0f * bw, 1.5f);
                g.setColor(c_text.withAlpha(0.75f * alpha));
                g.strokeRoundedRect(it.pr.sx - bw, it.pr.sy - bw, 2.0f * bw, 2.0f * bw, 1.5f, 1.0f);
            } else if (it.kind == 2) {
                const float alpha = (0.25f + 0.70f * it.env) * (0.4f + 0.6f * it.pr.depth);
                if (std::abs(it.w.z) > 0.05f && it.env > 0.25f) {
                    const auto foot = cam.project(it.w.x, it.w.y, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
                    g.setColor(c_grain.withAlpha(0.28f * alpha));
                    g.drawLine(it.pr.sx, it.pr.sy, foot.sx, foot.sy, 0.8f);
                }
                const float rad = (1.8f + 2.2f * it.env) * it.pr.persp;
                g.setColor(c_grain.withAlpha(alpha));
                g.fillEllipse(it.pr.sx - rad, it.pr.sy - rad, 2.0f * rad, 2.0f * rad);
            } else {
                const float alpha = 0.45f + 0.55f * it.pr.depth;
                g.setColor(c_head.withAlpha(alpha));
                g.strokeEllipse(it.pr.sx - 4.0f, it.pr.sy - 4.0f, 8.0f, 8.0f, 1.2f);
            }
        }
        gramsci::sphere::drawSphereGrid(g, cam, sg, rst, true);
        gramsci::sphere::drawCardinalLabels(*this, g, cam, sg, rst);
    }
#endif

    bool headerCountFits(float W) const {
        const float iw = textWidth(voiceCountText(), 8.5f);
        const float nw = textWidth(kObj, 8.5f);
        float bw = 0.0f;
#ifdef GR_SPAT_GRAIN
        if (badgeShown()) bw = textWidth(badgeText(), ob::kFont) + 28.0f;
#endif
        return 8.0f + nw + 8.0f + bw + iw + 6.0f <= W;
    }

    void drawHeader(gramsci::Graphics& g, float W, float hh) {
        g.setColor(c_panel);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, hh - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, hh, W - 1.0f, hh, 1.0f);
        }
        const float cy = hh * 0.5f;
        float rightLimit = W - 22.0f;
        if (headerCountFits(W)) {
            const std::string info = voiceCountText();
            const float iw = textWidth(info, 8.5f);
            g.setColor(c_text.withAlpha(0.85f));
            drawTextCY(g, info, W - 22.0f - iw, cy, iw + 4.0f, 8.5f);
            rightLimit = W - 28.0f - iw;
        }
#ifdef GR_SPAT_GRAIN
        if (badgeShown()) {
            const ob::Box bb = badgeAt(W, hh);
            ob::drawBadge(*this, g, bb, badgeText(), false, menu.open, badgeColors());
            rightLimit = bb.x - 6.0f;
        }
#endif
        if (8.0f + textWidth(kObj, 8.5f) <= rightLimit)
            drawObjectName(g, kObj, 8.0f, cy, 8.5f, c_text, c_panel);
        g.setColor(c_text.withAlpha(0.75f));
        const float d = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy + d, W - 11.0f, cy - d, 1.4f);
        g.drawLine(W - 11.0f, cy - d, W - 8.0f, cy + d, 1.4f);
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float hh = headerH(), top = hh, bodyH = std::max(1.0f, H - top);
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        if (hh > 0.0f) drawHeader(g, W, hh);
        if (!expanded) return;
#ifdef GR_SPAT_GRAIN
        if (view_mode == ViewRadar2D) {
            drawRadar2D(g, 0.0f, top, W, bodyH);
        } else if (view_mode == ViewRadar3D) {
            drawRadar3D(g, 0.0f, top, W, bodyH);
        } else if (view_mode == ViewWave2D || view_mode == ViewWave3D) {
            const float splitX = wavePaneW();
            drawWaveform(g, 0.0f, top, splitX, bodyH, false);
            g.setColor(c_border);
            g.drawLine(splitX, top + 2.0f, splitX, H - 2.0f, 1.0f);
            if (view_mode == ViewWave3D) drawRadar3D(g, splitX, top, W - splitX, bodyH);
            else drawRadar2D(g, splitX, top, W - splitX, bodyH);
        } else {
            drawWaveform(g, 0.0f, top, W, bodyH, hh <= 0.0f);
        }
        if (hh <= 0.0f && view_mode != ViewWave) {
            const std::string info = voiceCountText();
            const float iw = textWidth(info, 8.5f);
            g.setColor(c_text.withAlpha(0.85f));
            drawTextCY(g, info, W - 6.0f - iw, top + 10.0f, iw + 4.0f, 8.5f);
        }
        if (badgeShown() && menu.open)
            ob::drawMenu(*this, g, W, H, hh, order, menu.hover, false, badgeColors(), false);
#else
        drawWaveform(g, 0.0f, top, W, bodyH, hh <= 0.0f);
#endif
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    // ------------------------------------------------------------------ mouse
    float normX(float x) const {
        return std::clamp((x - 2.0f) / std::max(1.0f, wavePaneW() - 4.0f), 0.0f, 1.0f);
    }

    void setWaveWindow(float a, float b) {
        const float lo = std::clamp(std::min(a, b), 0.0f, 1.0f);
        const float hi = std::clamp(std::max(a, b), 0.0f, 1.0f);
        const float k = unitToNorm();
        const float centerU = normToUnit(0.5f * (lo + hi));
        const float jU = k > 0.0f ? (0.5f * (hi - lo)) / k : 0.0f;
        par.pos = centerU;
        jit.pos = std::max(0.0f, jU);
        scan_acc = 0.0;
        repaint(gramsci::LAYER_ALL);
    }

    void pressWave(float x, float y, int mods) {
        const bool shift = (mods & 1) != 0;
        const float n = normX(x);
        if (!shift && clicks.press(x, y)) {
            jit.pos = 0.0f;
            scan_acc = 0.0;
            drag_target = DragNone;
            clickAt(x, true);
            return;
        }
        if (shift) {
            drag_target = DragWaveRange;
            wave_anchor = n;
            drag_x0 = x;
            drag_moved = false;
            return;
        }
        const float uw = std::max(1.0f, wavePaneW() - 4.0f);
        const float pn = effectiveNormPos();
        const float jr = std::clamp(jit.pos * unitToNorm(), 0.0f, 1.0f);
        const float a = std::clamp(pn - jr, 0.0f, 1.0f), b = std::clamp(pn + jr, 0.0f, 1.0f);
        const float xa = 2.0f + a * uw, xb = 2.0f + b * uw;
        if (jr > 0.005f && std::abs(x - xa) <= 6.0f && std::abs(x - xa) <= std::abs(x - xb)) {
            drag_target = DragWaveLeft;
            wave_anchor = b;
            return;
        }
        if (jr > 0.005f && std::abs(x - xb) <= 6.0f) {
            drag_target = DragWaveRight;
            wave_anchor = a;
            return;
        }
        drag_target = DragWave;
        clickAt(x, true);
    }

#ifdef GR_SPAT_GRAIN
    // ------------------------------------------------------------------ Ambisonics order badge (out amb)
    bool badgeShown() const { return headerH() > 0.0f && out_mode == 0 && width() >= 140; }
    std::string badgeText() const { return ob::text(order, false, 0, amb::channelsForOrder(order)); }
    ob::Colors badgeColors() const { return {c_panel, c_bg, c_border, c_text, c_hl, c_warn}; }
    ob::Box badgeAt(float W, float hh) const {
        const float iw = textWidth(voiceCountText(), 8.5f);
        const float right = headerCountFits(W) ? (W - 28.0f - iw) : (W - 22.0f);
        return ob::badgeBox(*this, right, hh, badgeText());
    }

    void setOrder(int o) {
        o = std::clamp(o, 0, amb::kMaxOrder);
        if (o == order) return;
        order = o;
        updateGraph();
        repaint(gramsci::LAYER_ALL);
        if (hdr.canvas) canvas_dirty(hdr.canvas, 1);
    }

    void mouseMoved(float x, float y, int) {
        if (!menu.open) return;
        const float hh = headerH();
        if (hh <= 0.0f) return;
        const int c = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), hh, false, x, y, false);
        if (c != menu.hover) {
            menu.hover = c;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void saveLayout(StateWriter& w) {
        if (order != ord_args) w.msg("order", {static_cast<float>(order)});
    }
#endif

    // click: a grain at that position (and the position of the next ones); the audio thread starts it
    void mousePressed(float x, float y, int, int mods) {
        const float hh = headerH();
#ifdef GR_SPAT_GRAIN
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float top = hh, bodyH = std::max(1.0f, H - top);
        if (menu.open) {
            const int code = hh > 0.0f ? ob::cellAt(W, H, hh, false, x, y, false) : ob::kNone;
            menu = {};
            if (code >= 0) setOrder(code);
            drag_target = DragNone;
            repaint(gramsci::LAYER_ALL);
            return;
        }
#endif
        if (hh > 0.0f && y <= hh) {
            const float W2 = static_cast<float>(width());
            if (!expanded || x >= W2 - 20.0f) {
                setExpanded(!expanded);
                drag_target = DragNone;
                return;
            }
#ifdef GR_SPAT_GRAIN
            if (badgeShown() && badgeAt(W, hh).contains(x, y)) {
                menu.open = true;
                drag_target = DragNone;
                repaint(gramsci::LAYER_ALL);
                return;
            }
#endif
            drag_target = DragNone;
            return;
        }
#ifdef GR_SPAT_GRAIN
        const bool shift = (mods & 1) != 0;
        if (view_mode == ViewWave2D || view_mode == ViewWave3D) {
            const float splitX = wavePaneW();
            if (x < splitX) {
                pressWave(x, y, mods);
                return;
            }
            if (view_mode == ViewWave3D) {
                if (clicks.press(x, y)) {
                    cam.setPreset(gramsci::sphere::ViewPreset::View3D);
                    drag_target = DragNone;
                    repaint(gramsci::LAYER_ALL);
                } else {
                    drag_target = DragOrbit3D;
                    drag_x0 = x; drag_y0 = y;
                    drag_yaw0 = cam.yaw; drag_pitch0 = cam.pitch;
                }
                return;
            }
            if (!shift && clicks.press(x, y)) {
                jit.azi = 0.0f; jit.rho = 0.0f;
                drag_target = DragNone;
                repaint(gramsci::LAYER_ALL);
                return;
            }
            drag_target = shift ? DragRadarRange : DragRadar2D;
            if (shift) rangeRadar2D(x, y, splitX, top, W - splitX, bodyH);
            else clickRadar2D(x, y, splitX, top, W - splitX, bodyH, true);
            return;
        }
        if (view_mode == ViewRadar2D) {
            if (!shift && clicks.press(x, y)) {
                jit.azi = 0.0f; jit.rho = 0.0f;
                drag_target = DragNone;
                repaint(gramsci::LAYER_ALL);
                return;
            }
            drag_target = shift ? DragRadarRange : DragRadar2D;
            if (shift) rangeRadar2D(x, y, 0.0f, top, W, bodyH);
            else clickRadar2D(x, y, 0.0f, top, W, bodyH, true);
            return;
        }
        if (view_mode == ViewRadar3D) {
            if (clicks.press(x, y)) {
                cam.setPreset(gramsci::sphere::ViewPreset::View3D);
                drag_target = DragNone;
                repaint(gramsci::LAYER_ALL);
            } else {
                drag_target = DragOrbit3D;
                drag_x0 = x; drag_y0 = y;
                drag_yaw0 = cam.yaw; drag_pitch0 = cam.pitch;
            }
            return;
        }
#endif
        pressWave(x, y, mods);
    }

    void mouseDragged(float x, float y, float, float, int) {
#ifdef GR_SPAT_GRAIN
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float top = headerH(), bodyH = std::max(1.0f, H - top);
        if (drag_target == DragOrbit3D) {
            cam.orbitDelta(x - drag_x0, y - drag_y0, drag_yaw0, drag_pitch0);
            repaint(gramsci::LAYER_ALL);
            return;
        }
        if (drag_target == DragRadar2D || drag_target == DragRadarRange) {
            const float rx = (view_mode == ViewWave2D) ? wavePaneW() : 0.0f;
            const float rw = W - rx;
            if (drag_target == DragRadarRange) rangeRadar2D(x, y, rx, top, rw, bodyH);
            else clickRadar2D(x, y, rx, top, rw, bodyH, false);
            return;
        }
#endif
        if (drag_target == DragWaveLeft || drag_target == DragWaveRight) {
            setWaveWindow(wave_anchor, normX(x));
            return;
        }
        if (drag_target == DragWaveRange) {
            if (!drag_moved && std::abs(x - drag_x0) >= 3.0f) drag_moved = true;
            if (drag_moved) setWaveWindow(wave_anchor, normX(x));
            return;
        }
        if (drag_target == DragWave) {
            (void)y;
            clickAt(x, false);
        }
    }

    void mouseReleased(float, float, int) {
        if (drag_target == DragWaveRange && !drag_moved) {
            const float k = unitToNorm();
            const float pn = effectiveNormPos();
            jit.pos = std::max(0.0f, k > 0.0f ? std::abs(wave_anchor - pn) / k : 0.0f);
            repaint(gramsci::LAYER_ALL);
        }
        drag_target = DragNone;
    }

#ifdef GR_SPAT_GRAIN
    void rangeRadar2D(float x, float y, float rx, float ry, float rw, float rh) {
        const gramsci::plane::Layout L = radarLayout(rx, ry, rw, rh);
        float az = 0.0f, el = 0.0f, r = 1.0f;
        gramsci::spk::worldToSpherical(L.wx(x), L.wy(y), 0.0f, az, el, r);
        const float effAzi = gramsci::spk::wrap180(par.azi + static_cast<float>(rot_acc));
        jit.azi = std::clamp(std::abs(gramsci::spk::wrap180(az - effAzi)), 0.0f, 180.0f);
        jit.rho = std::clamp(std::abs(r - par.rho), 0.0f, radar_extent * 1.5f);
        repaint(gramsci::LAYER_ALL);
    }

    void clickRadar2D(float x, float y, float rx, float ry, float rw, float rh, bool fire) {
        const gramsci::plane::Layout L = radarLayout(rx, ry, rw, rh);
        const float wx = L.wx(x), wy = L.wy(y);
        float az = 0.0f, el = 0.0f, r = 1.0f;
        gramsci::spk::worldToSpherical(wx, wy, 0.0f, az, el, r);
        par.azi = az;
        par.rho = std::clamp(r, 0.0f, radar_extent * 1.5f);
        rot_acc = 0.0;
        if (fire) {
            ui_azi.store(par.azi, std::memory_order_relaxed);
            ui_rho.store(par.rho, std::memory_order_relaxed);
            ui_has_spat.store(true, std::memory_order_release);
            ui_seq.fetch_add(1, std::memory_order_release);
        }
        repaint(gramsci::LAYER_ALL);
    }
#endif

    void clickAt(float x, bool fire) {
        const float n = normX(x);
        par.pos = normToUnit(n);
        scan_acc = 0.0;
        if (fire) {
            ui_has_spat.store(false, std::memory_order_relaxed);
            ui_pos.store(n, std::memory_order_relaxed);
            ui_seq.fetch_add(1, std::memory_order_release);
        }
        repaint(gramsci::LAYER_ALL);
    }

    void sizeTo(float w, float h) {
        setSize(w, h);
        expected_w = width();
        expected_h = height();
    }

    void onResized(int, int h) {
        if (expanded && h >= 48) expanded_h = h;
        pk_dirty = true;
        repaint(gramsci::LAYER_ALL);
    }

    // --------------------------------------------------------------- messages
    void onBang(int) { trigger(randomized()); }

    void onFloat(int, float f) {
        Spec s = randomized();
        s.pos = f * unitToNorm();
        trigger(s);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "grain") grainMessage(argc, argv);
        else if (sel == "trig") trigger(randomized());
        else if (sel == "stop") { pool.stopAll(); }
        else if (sel == "clear") { pool.clear(); }
        else if (sel == "reset") {
            const std::string sub = (argc >= 1 && argv[0].a_type == A_SYMBOL) ? atom_getsymbol(argv)->s_name : "";
            if (sub == "rot" || sub == "rotate") rot_acc = 0.0;
            else if (sub == "scan") scan_acc = 0.0;
            else { scan_acc = 0.0; rot_acc = 0.0; auto_wait = 0.0; }
            repaint(gramsci::LAYER_ALL);
        }
        else if (sel == "resetrot" || sel == "rotreset") { rot_acc = 0.0; repaint(gramsci::LAYER_ALL); }
        else if (sel == "resetscan" || sel == "scanreset") { scan_acc = 0.0; repaint(gramsci::LAYER_ALL); }
        else if (sel == "refresh") refreshBuffer();
        else if (sel == "set") setParam("buffer", argc, argv);
        else if (sel == "jitter") {
            if (argc >= 2 && argv[0].a_type == A_SYMBOL)
                setParam((std::string("j") + atom_getsymbol(argv)->s_name).c_str(), argc - 1, argv + 1);
        }
        else if (sel == "range") {
            if (argc >= 2 && argv[0].a_type == A_SYMBOL) {
                const std::string target = std::string(atom_getsymbol(argv)->s_name) + "range";
                if (!setParam(target, argc - 1, argv + 1))
                    pd_error(&hdr.pd, "%s: unknown range parameter: %s", kObj, atom_getsymbol(argv)->s_name);
            }
        }
        else if (sel == "info") emitInfo();
        else if (sel == "properties") {}
        else if (!setParam(sel, argc, argv))
            pd_error(&hdr.pd, "%s: unknown message: %s", kObj, sel.c_str());
    }

    static std::string numberText(float v) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", static_cast<double>(v));
        return buf;
    }

    static float num(int argc, t_atom* argv, int i, float d) {
        return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d;
    }

    // grain <values> or grain <name> <value> ... (the positional values may be followed by names)
    void grainMessage(int argc, t_atom* argv) {
        Spec s = currentSpec();
        const float toNorm = unitToNorm();
        // positional: pos dur rate dB then pan | azi el rho, then env
        const int nPos = kSpat ? 7 : 5;
        int i = 0;
        for (int k = 0; k < nPos && i < argc && argv[i].a_type == A_FLOAT; ++k, ++i) {
            const float v = atom_getfloat(&argv[i]);
            switch (k) {
                case 0: s.pos = v * toNorm; break;
                case 1: s.dur = std::max(1.0f, v); break;
                case 2: s.rate = v; break;
                case 3: s.db = v; break;
                case 4: if constexpr (kSpat) s.azi = v; else s.pan = std::clamp(v, -1.0f, 1.0f); break;
                case 5: s.el = std::clamp(v, -90.0f, 90.0f); break;
                case 6: s.rho = std::max(0.0f, v); break;
            }
        }
        auto envAt = [&](int j) {
            if (argv[j].a_type == A_SYMBOL) {
                const int e = grain::envFromName(atom_getsymbol(&argv[j])->s_name);
                if (e >= 0) s.env = e;
            } else {
                s.env = std::clamp(static_cast<int>(atom_getfloat(&argv[j])), 0, grain::kEnvCount - 1);
            }
        };
        if (i < argc && (argv[i].a_type == A_FLOAT || grain::envFromName(atom_getsymbol(&argv[i])->s_name) >= 0)) envAt(i++);
        while (i + 1 < argc) {
            if (argv[i].a_type != A_SYMBOL) { ++i; continue; }
            const std::string key = atom_getsymbol(&argv[i])->s_name;
            const float v = num(argc, argv, i + 1, 0.0f);
            if (key == "env") envAt(i + 1);
            else if (key == "envrev") s.env_rev = v != 0.0f;
            else if (key == "pos") s.pos = v * toNorm;
            else if (key == "dur") s.dur = std::max(1.0f, v);
            else if (key == "rate") s.rate = v;
            else if (key == "st" || key == "pitch") s.rate = std::pow(2.0f, v / 12.0f);
            else if (key == "db") s.db = v;
            else if (key == "amp") s.db = v > 1e-6f ? 20.0f * std::log10(v) : -120.0f;
            else if (key == "pan") s.pan = std::clamp(v, -1.0f, 1.0f);
            else if (key == "azi") s.azi = v;
            else if (key == "el") s.el = std::clamp(v, -90.0f, 90.0f);
            else if (key == "rho") s.rho = std::max(0.0f, v);
            else if (key == "spread") s.spread = std::clamp(v, 0.0f, 1.0f);
            else if (key == "chan") s.chan = std::clamp(static_cast<int>(v), -1, grain::kMaxBufCh - 1);
            else if (key == "at") s.at = std::max(0.0f, v);
            else {
                pd_error(&hdr.pd, "%s: grain: unknown name %s", kObj, key.c_str());
                return;
            }
            i += 2;
        }
        trigger(s);
    }

    // [<param> a b] still works but is the same as [r<param> a b]; the plain name is one absolute value
    void deprecatedRange(const std::string& sel) {
        pd_error(&hdr.pd, "%s: [%s a b] is deprecated: [%s x] is one absolute value, [j%s x] a random deviation and "
                 "[r%s a b] a random range", kObj, sel.c_str(), sel.c_str(), sel.c_str(), sel.c_str());
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& selIn, int argc, t_atom* argv) {
        std::string sel = selIn;
        if (sel.size() > 2 && sel[0] == 'r') {                  // r<param> a b = <param>range a b
            static const char* const names[] = {"pos", "dur", "rate", "st", "pitch", "db", "pan", "azi", "el", "rho", "spread"};
            for (const char* nm : names) {
                if (sel.compare(1, std::string::npos, nm) == 0) { sel = std::string(nm) + "range"; break; }
            }
        }
        auto n = [&](float d) { return num(argc, argv, 0, d); };
        auto b = [&](bool d) { return argc > 0 ? n(d ? 1.0f : 0.0f) != 0.0f : d; };
        if (sel == "buffer") {
            std::string name = argc > 0 && argv[0].a_type == A_SYMBOL ? atom_getsymbol(argv)->s_name : "";
            buffer_name = name;
            refreshBuffer();
        }
        else if (sel == "voices") pool.limit = std::clamp(static_cast<int>(n(32.0f)), 1, grain::kMaxVoices);
        else if (sel == "steal") pool.steal = b(false);
        else if (sel == "loop") pool.loop = b(false);
        else if (sel == "srcomp" || sel == "srsync") sr_sync = b(true);
        else if (sel == "sr") src.setArraySr(std::max(0.0f, n(0.0f)), this);
        else if (sel == "interp") pool.interp = gramsci::choiceIndex(argc, argv, {"none", "linear", "cubic"}, pool.interp);
        else if (sel == "unit") {
            const bool ms = gramsci::choiceIndex(argc, argv, {"norm", "ms"}, unit_ms ? 1 : 0) == 1;
            if (ms != unit_ms) {              // the same place and margin in the new unit
                const float k = unitToNorm();
                const float normP = par.pos * k;
                const float normJ = jit.pos * k;
                unit_ms = ms;
                const float k2 = unitToNorm();
                par.pos = ms ? (k2 > 0.0f ? normP / k2 : 0.0f) : normP;
                jit.pos = ms ? (k2 > 0.0f ? normJ / k2 : 0.0f) : normJ;
            }
        }
        else if (sel == "chan") par.chan = std::clamp(static_cast<int>(n(-1.0f)), -1, grain::kMaxBufCh - 1);
        else if (sel == "gain") level_db = n(0.0f);
        else if (sel == "mute") mute = b(false);
        else if (sel == "pos") {
            if (argc >= 2) { deprecatedRange(sel); setLinearRange(par.pos, jit.pos, n(0.0f), num(argc, argv, 1, 0.0f), -1.0e6f, 1.0e6f); }
            else par.pos = n(0.0f);
            scan_acc = 0.0;
        }
        else if (sel == "posrange" && argc >= 1) { const float a = n(0.0f); setLinearRange(par.pos, jit.pos, a, num(argc, argv, 1, a), -1.0e6f, 1.0e6f); scan_acc = 0.0; }
        else if (sel == "posmin" || sel == "minpos") { setLinearBound(par.pos, jit.pos, false, n(0.0f), -1.0e6f, 1.0e6f); scan_acc = 0.0; }
        else if (sel == "posmax" || sel == "maxpos") { setLinearBound(par.pos, jit.pos, true, n(0.0f), -1.0e6f, 1.0e6f); scan_acc = 0.0; }
        else if (sel == "dur") {
            if (argc >= 2) { deprecatedRange(sel); setDurRange(n(80.0f), num(argc, argv, 1, 80.0f)); }
            else par.dur = std::clamp(n(80.0f), 1.0f, 60000.0f);
        }
        else if (sel == "durrange" && argc >= 1) { const float a = n(80.0f); setDurRange(a, num(argc, argv, 1, a)); }
        else if (sel == "durmin" || sel == "mindur") setDurBound(false, n(80.0f));
        else if (sel == "durmax" || sel == "maxdur") setDurBound(true, n(80.0f));
        else if (sel == "rate") {
            if (argc >= 2) { deprecatedRange(sel); setRateRange(n(1.0f), num(argc, argv, 1, 1.0f)); }
            else par.rate = std::clamp(n(1.0f), -64.0f, 64.0f);
        }
        else if (sel == "raterange" && argc >= 1) { const float a = n(1.0f); setRateRange(a, num(argc, argv, 1, a)); }
        else if (sel == "ratemin" || sel == "minrate") setRateBound(false, n(1.0f));
        else if (sel == "ratemax" || sel == "maxrate") setRateBound(true, n(1.0f));
        else if (sel == "st" || sel == "pitch") {
            if (argc >= 2) { deprecatedRange(sel); setStRange(n(0.0f), num(argc, argv, 1, 0.0f)); }
            else par.rate = std::pow(2.0f, n(0.0f) / 12.0f);
        }
        else if (sel == "strange" && argc >= 1) { const float a = n(0.0f); setStRange(a, num(argc, argv, 1, a)); }
        else if (sel == "stmin" || sel == "minst") setStBound(false, n(0.0f));
        else if (sel == "stmax" || sel == "maxst") setStBound(true, n(0.0f));
        else if (sel == "db") {
            if (argc >= 2) { deprecatedRange(sel); setLinearRange(par.db, jit.db, n(0.0f), num(argc, argv, 1, 0.0f), -120.0f, 24.0f); }
            else par.db = n(0.0f);
        }
        else if (sel == "dbrange" && argc >= 1) { const float a = n(0.0f); setLinearRange(par.db, jit.db, a, num(argc, argv, 1, a), -120.0f, 24.0f); }
        else if (sel == "dbmin" || sel == "mindb") setLinearBound(par.db, jit.db, false, n(0.0f), -120.0f, 24.0f);
        else if (sel == "dbmax" || sel == "maxdb") setLinearBound(par.db, jit.db, true, n(0.0f), -120.0f, 24.0f);
        else if (sel == "env") {
            const int e = argc > 0 && argv[0].a_type == A_SYMBOL ? grain::envFromName(atom_getsymbol(argv)->s_name)
                                                                  : std::clamp(static_cast<int>(n(0.0f)), 0, grain::kEnvCount - 1);
            if (e >= 0) par.env = e;
            else pd_error(&hdr.pd, "%s: unknown envelope", kObj);
        }
        else if (sel == "jpos") jit.pos = std::max(0.0f, n(0.0f));
        else if (sel == "jdur") jit.dur = std::clamp(n(0.0f), 0.0f, 1.0f);
        else if (sel == "jrate" || sel == "jst") jit.rate = std::clamp(n(0.0f), 0.0f, 120.0f);
        else if (sel == "rev" || sel == "revprob" || sel == "reverse") rev_prob = std::clamp(n(0.0f), 0.0f, 1.0f);
        else if (sel == "envrev") env_rev_prob = std::clamp(n(0.0f), 0.0f, 1.0f);
        else if (sel == "envbidir") env_rev_prob = b(true) ? 0.5f : 0.0f;
        else if (sel == "bidir" || sel == "mirror" || sel == "ratebidir") rev_prob = b(true) ? 0.5f : 0.0f;
        else if (sel == "jdb") jit.db = std::max(0.0f, n(0.0f));
        else if (sel == "jtime") jit.time = std::clamp(n(0.0f), 0.0f, 1.0f);
        else if (sel == "density") density = std::clamp(n(20.0f), 0.01f, 20000.0f);
        else if (sel == "auto") { auto_on = b(true); if (auto_on) auto_wait = 0.0; }
        else if (sel == "scan") scan = n(0.0f);
        else if (sel == "seed") { seed_val = std::clamp(static_cast<int>(n(1.0f)), 1, 1000000); rng.seed(static_cast<uint32_t>(seed_val)); }
        else if (sel == "header" || sel == "showheader") {
            show_header = b(true);
#ifdef GR_SPAT_GRAIN
            if (!show_header) menu = {};
#endif
        }
        else if (sel == "guifps" || sel == "fps") { if (n(0.0f) > 0) setGuiFps(std::clamp(n(20.0f), 1.0f, 120.0f)); }
        else if (sel == "dark") { setTheme(n(1.0f) != 0.0f); clearThemeName(); }
        else if (setSpatParam(sel, argc, argv)) {}
        else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    bool setSpatParam(const std::string& sel, int argc, t_atom* argv) {
        auto n = [&](float d) { return num(argc, argv, 0, d); };
        if constexpr (!kSpat) {
            if (sel == "channels") {
                channels = std::clamp(static_cast<int>(n(2.0f)), 1, grain::kMaxOut);
                updateGraph();
            }
            else if (sel == "pan") {
                if (argc >= 2) { deprecatedRange(sel); setLinearRange(par.pan, jit.pan, n(0.0f), num(argc, argv, 1, 0.0f), -1.0f, 1.0f); }
                else par.pan = std::clamp(n(0.0f), -1.0f, 1.0f);
            }
            else if (sel == "panrange" && argc >= 1) { const float a = n(0.0f); setLinearRange(par.pan, jit.pan, a, num(argc, argv, 1, a), -1.0f, 1.0f); }
            else if (sel == "panmin" || sel == "minpan") setLinearBound(par.pan, jit.pan, false, n(0.0f), -1.0f, 1.0f);
            else if (sel == "panmax" || sel == "maxpan") setLinearBound(par.pan, jit.pan, true, n(0.0f), -1.0f, 1.0f);
            else if (sel == "jpan") jit.pan = std::clamp(n(0.0f), 0.0f, 2.0f);
            else return false;
            return true;
        }
#ifdef GR_SPAT_GRAIN
        namespace sk = gramsci::spkengine;
        if (sel == "azi") {
            if (argc >= 2) { deprecatedRange(sel); setLinearRange(par.azi, jit.azi, n(0.0f), num(argc, argv, 1, 0.0f), -1.0e4f, 1.0e4f); }
            else par.azi = n(0.0f);
            rot_acc = 0.0;
        }
        else if (sel == "azirange" && argc >= 1) { const float a = n(0.0f); setLinearRange(par.azi, jit.azi, a, num(argc, argv, 1, a), -1.0e4f, 1.0e4f); rot_acc = 0.0; }
        else if (sel == "azimin" || sel == "minazi") { setLinearBound(par.azi, jit.azi, false, n(0.0f), -1.0e4f, 1.0e4f); rot_acc = 0.0; }
        else if (sel == "azimax" || sel == "maxazi") { setLinearBound(par.azi, jit.azi, true, n(0.0f), -1.0e4f, 1.0e4f); rot_acc = 0.0; }
        else if (sel == "el") {
            if (argc >= 2) { deprecatedRange(sel); setLinearRange(par.el, jit.el, n(0.0f), num(argc, argv, 1, 0.0f), -90.0f, 90.0f); }
            else par.el = std::clamp(n(0.0f), -90.0f, 90.0f);
        }
        else if (sel == "elrange" && argc >= 1) { const float a = n(0.0f); setLinearRange(par.el, jit.el, a, num(argc, argv, 1, a), -90.0f, 90.0f); }
        else if (sel == "elmin" || sel == "minel") setLinearBound(par.el, jit.el, false, n(0.0f), -90.0f, 90.0f);
        else if (sel == "elmax" || sel == "maxel") setLinearBound(par.el, jit.el, true, n(0.0f), -90.0f, 90.0f);
        else if (sel == "rho") {
            if (argc >= 2) { deprecatedRange(sel); setLinearRange(par.rho, jit.rho, n(1.0f), num(argc, argv, 1, 1.0f), 0.0f, 100.0f); }
            else par.rho = std::max(0.0f, n(1.0f));
        }
        else if (sel == "rhorange" && argc >= 1) { const float a = n(1.0f); setLinearRange(par.rho, jit.rho, a, num(argc, argv, 1, a), 0.0f, 100.0f); }
        else if (sel == "rhomin" || sel == "minrho") setLinearBound(par.rho, jit.rho, false, n(1.0f), 0.0f, 100.0f);
        else if (sel == "rhomax" || sel == "maxrho") setLinearBound(par.rho, jit.rho, true, n(1.0f), 0.0f, 100.0f);
        else if (sel == "spread") {
            if (argc >= 2) { deprecatedRange(sel); setLinearRange(par.spread, jit.spread, n(0.0f), num(argc, argv, 1, 0.0f), 0.0f, 1.0f); }
            else par.spread = std::clamp(n(0.0f), 0.0f, 1.0f);
        }
        else if (sel == "spreadrange" && argc >= 1) { const float a = n(0.0f); setLinearRange(par.spread, jit.spread, a, num(argc, argv, 1, a), 0.0f, 1.0f); }
        else if (sel == "spreadmin" || sel == "minspread") setLinearBound(par.spread, jit.spread, false, n(0.0f), 0.0f, 1.0f);
        else if (sel == "spreadmax" || sel == "maxspread") setLinearBound(par.spread, jit.spread, true, n(0.0f), 0.0f, 1.0f);
        else if (sel == "jazi") jit.azi = std::max(0.0f, n(0.0f));
        else if (sel == "jel") jit.el = std::max(0.0f, n(0.0f));
        else if (sel == "jrho") jit.rho = std::max(0.0f, n(0.0f));
        else if (sel == "jspread") jit.spread = std::clamp(n(0.0f), 0.0f, 1.0f);
        else if (sel == "rotate") rotate = n(0.0f);
        else if (sel == "out") {
            out_mode = gramsci::choiceIndex(argc, argv, {"amb", "vbap", "dbap", "pair"}, out_mode);
            if (out_mode > 0) {
                eng.law = out_mode == 1 ? sk::Law::Vbap : out_mode == 2 ? sk::Law::Dbap : sk::Law::Pair;
                eng.rebuild();
            }
            updateGraph();
        }
        else if (sel == "order") { order = std::clamp(static_cast<int>(n(1.0f)), 0, amb::kMaxOrder); updateGraph(); }
        else if (sel == "norm") norm = static_cast<amb::Norm>(gramsci::choiceIndex(argc, argv, {"sn3d", "n3d", "maxn"}, static_cast<int>(norm)));
        else if (sel == "dist") use_dist = n(1.0f) != 0.0f;
        else if (sel == "rolloff") { rolloff_db = std::max(0.0f, n(6.0f)); eng.rolloff_db = rolloff_db; }
        else if (sel == "att") eng.att_db = std::max(0.0f, n(6.0f));
        else if (sel == "blur") eng.blur = std::max(0.0f, n(0.1f));
        else if (sel == "dim") {
            eng.dim = static_cast<sk::Dim>(gramsci::choiceIndex(argc, argv, {"auto", "2d", "3d"}, static_cast<int>(eng.dim)));
            speakersChanged();
        }
        else if (sel == "layout") {
            const std::string v = argc > 0 ? (argv[0].a_type == A_SYMBOL ? atom_getsymbol(argv)->s_name
                                                                         : numberText(atom_getfloat(argv))) : "";
            if (v == "custom" || v.empty()) return true;
            setLayout(v, true);
        }
        else if (sel == "ring") {
            const int cnt = std::clamp(static_cast<int>(n(4.0f)), 1, gramsci::panlaw::kMaxSpeakers);
            const float off = num(argc, argv, 1, cnt % 2 == 0 ? 180.0f / static_cast<float>(cnt) : 0.0f);
            eng.speakers = gramsci::spk::speakerRing(cnt, off, num(argc, argv, 2, 0.0f));
            eng.route.clear();
            layout_name = "custom";
            spk_explicit = true;
            speakersChanged();
        }
        else if (sel == "speakers") {                      // az el az el ...
            std::vector<gramsci::spk::Speaker> list;
            for (int i = 0; i + 1 < argc; i += 2) {
                gramsci::spk::Speaker s;
                s.az = num(argc, argv, i, 0.0f);
                s.el = std::clamp(num(argc, argv, i + 1, 0.0f), -90.0f, 90.0f);
                list.push_back(s);
            }
            if (list.empty()) return true;
            eng.speakers = list;
            eng.route.clear();
            layout_name = "custom";
            spk_explicit = true;
            speakersChanged();
        }
        else if (sel == "scene") {
            initial_scene = argc > 0 && argv[0].a_type == A_SYMBOL ? atom_getsymbol(argv)->s_name : "none";
            if (scene) {
                if (last_pub_particles > 0) {
                    scene->publishParticles({});
                    last_pub_particles = 0;
                }
                scene->setScene(initial_scene, canvas(), false);
            }
        }
        else if (sel == "view") {
            if (argc > 0 && argv[0].a_type == A_FLOAT)
                view_mode = std::clamp(static_cast<int>(atom_getfloat(&argv[0])), static_cast<int>(ViewWave), static_cast<int>(ViewWave3D));
            else if (argc > 0 && argv[0].a_type == A_SYMBOL)
                view_mode = parseViewModeName(atom_getsymbol(argv)->s_name, view_mode);
            pk_dirty = true;
        }
        else if (sel == "extent") {
            radar_extent = std::clamp(n(1.5f), 0.5f, 20.0f);
        }
        else if (sel == "particles") {
            pub_particles = n(1.0f) != 0.0f;
            if (!pub_particles && last_pub_particles > 0 && scene && scene->joined()) {
                scene->publishParticles({});
                last_pub_particles = 0;
            }
        }
        else if (sel == "view3d") {
            const int p = gramsci::choiceIndex(argc, argv, {"3d", "top", "front", "side"}, static_cast<int>(cam.preset));
            cam.setPreset(static_cast<gramsci::sphere::ViewPreset>(p));
        }
        else if (sel == "cam" && argc >= 2) {
            cam.preset = gramsci::sphere::ViewPreset::View3D;
            cam.ortho = false;
            cam.yaw = gramsci::spk::wrap180(num(argc, argv, 0, cam.yaw));
            cam.pitch = std::clamp(num(argc, argv, 1, cam.pitch), -89.9f, 89.9f);
        }
        else return false;
        return true;
#endif
        return false;
    }

    void updateGraph() {
        if (!split && dsp_outs > 0 && outputsWanted() != dsp_outs) canvas_update_dsp();
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Buffer");
        b.addText("Buffer (array name)", "buffer", buffer_name.c_str());
        b.addCombo("Position unit", "unit", unit_ms ? 1 : 0, {"norm", "ms"});
        b.addInt("Buffer channel (-1 = mix)", "chan", par.chan, -1, grain::kMaxBufCh - 1);
        b.addBool("Loop at the ends", "loop", pool.loop);
        b.addBool("Sync to buffer sample rate", "srsync", sr_sync);
        b.addCombo("Interpolation", "interp", pool.interp, {"none", "linear", "cubic"});

        b.section("Voices");
        b.addInt("Voices (maximum grains)", "voices", pool.limit, 1, grain::kMaxVoices);
        b.addBool("Steal the oldest when full", "steal", pool.steal);
        b.addFloat("Output gain (dB)", "gain", level_db, -120.0f, 24.0f);
        b.addBool("Mute", "mute", mute);

        b.section("Grain");
        b.addFloat("Position", "pos", par.pos, -1.0e6f, 1.0e6f);
        b.addFloat("Duration (ms)", "dur", par.dur, 1.0f, 60000.0f);
        b.addFloat("Rate (1 = original)", "rate", par.rate, -64.0f, 64.0f);
        b.addFloat("Level (dB)", "db", par.db, -120.0f, 24.0f);
        {
            std::vector<const char*> names;
            for (int i = 0; i < grain::kEnvCount; ++i) names.push_back(grain::envName(i));
            b.addCombo("Envelope", "env", par.env, names);
        }
        if constexpr (!kSpat) {
            b.addInt("Output channels", "channels", channels, 1, grain::kMaxOut);
            b.addFloat("Pan (-1 to 1)", "pan", par.pan, -1.0f, 1.0f);
        } else {
#ifdef GR_SPAT_GRAIN
            b.addFloat("Azimuth (deg)", "azi", par.azi, -1.0e4f, 1.0e4f);
            b.addFloat("Elevation (deg)", "el", par.el, -90.0f, 90.0f);
            b.addFloat("Distance (rho)", "rho", par.rho, 0.0f, 100.0f);
            b.addFloat("Spread (loudspeakers)", "spread", par.spread, 0.0f, 1.0f);
#endif
        }

        b.section("Automatic grains");
        b.addBool("Automatic", "auto", auto_on);
        b.addFloat("Density (grains/s)", "density", density, 0.01f, 20000.0f);
        b.addFloat("Scan (position/s)", "scan", scan, -1.0e4f, 1.0e4f);
        b.addFloat("Random: time (0-1)", "jtime", jit.time, 0.0f, 1.0f);
        b.addFloat("Random: position", "jpos", jit.pos, 0.0f, 1.0e6f);
        b.addFloat("Random: duration (0-1)", "jdur", jit.dur, 0.0f, 1.0f);
        b.addFloat("Random: rate (semitones)", "jrate", jit.rate, 0.0f, 120.0f);
        b.addFloat("Reverse probability (0-1)", "rev", rev_prob, 0.0f, 1.0f);
        b.addFloat("Envelope reverse probability (0-1)", "envrev", env_rev_prob, 0.0f, 1.0f);
        b.addFloat("Random: level (dB)", "jdb", jit.db, 0.0f, 120.0f);
        if constexpr (!kSpat) {
            b.addFloat("Random: pan", "jpan", jit.pan, 0.0f, 2.0f);
        } else {
#ifdef GR_SPAT_GRAIN
            b.addFloat("Random: azimuth (deg)", "jazi", jit.azi, 0.0f, 360.0f);
            b.addFloat("Random: elevation (deg)", "jel", jit.el, 0.0f, 180.0f);
            b.addFloat("Random: distance", "jrho", jit.rho, 0.0f, 100.0f);
            b.addFloat("Random: spread", "jspread", jit.spread, 0.0f, 1.0f);
            b.addFloat("Rotation (deg/s)", "rotate", rotate, -3600.0f, 3600.0f);
#endif
        }
        b.addInt("Random seed", "seed", seed_val, 1, 1000000);

#ifdef GR_SPAT_GRAIN
        b.section("Spatialization");
        b.addCombo("Output", "out", out_mode, {"amb", "vbap", "dbap", "pair"});
        b.addInt("Ambisonics order", "order", order, 0, amb::kMaxOrder);
        b.addCombo("Normalisation", "norm", static_cast<int>(norm), {"sn3d", "n3d", "maxn"});
        b.addBool("Distance cues", "dist", use_dist);
        b.addFloat("Rolloff outside (dB)", "rolloff", rolloff_db, 0.0f, 48.0f);
        b.addText("Loudspeaker layout", "layout", layout_name.c_str());
        b.addCombo("Loudspeaker dimension", "dim", static_cast<int>(eng.dim), {"auto", "2d", "3d"});
        b.addFloat("Attenuation outside (dB)", "att", eng.att_db, 0.0f, 48.0f);
        b.addFloat("Blur (dbap)", "blur", eng.blur, 0.0f, 10.0f);
        b.addText("Scene", "scene", initial_scene.c_str());
        b.addBool("Publish particles to scene", "particles", pub_particles);
#endif

        b.section("View");
        b.addBool("Header", "header", show_header);
#ifdef GR_SPAT_GRAIN
        b.addCombo("Display mode", "view", view_mode, {"wave", "radar2d", "radar3d", "wave+2d", "wave+3d"});
        b.addFloat("Radar extent", "extent", radar_extent, 0.5f, 20.0f);
#endif
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);
        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    // The loudspeakers are not properties (a list): they are saved as they are
    void saveState(StateWriter& w) {
        (void)w;
#ifdef GR_SPAT_GRAIN
        if (layout_name == "custom" && !eng.speakers.empty()) {
            Atoms a;
            for (const auto& s : eng.speakers)
                if (!s.imaginary) a.f(s.az).f(s.el);
            w.msg("speakers", a);
        }
#endif
    }

    bool savesProperty(const std::string& method) const {
        return !kSpat || method != "order";     // the order goes with the layout
    }

    // presets: the values of the grains and of the automatic mode, not the look
    void savePreset(StateWriter& w) {
        w.msg("pos", {par.pos});     w.msg("dur", {par.dur});
        w.msg("rate", {par.rate});   w.msg("jrate", {jit.rate});
        w.msg("rev", {rev_prob});
        w.msg("envrev", {env_rev_prob});
        w.msg("db", {par.db});       w.msg("env", Atoms().s(grain::envName(par.env)));
        w.msg("jpos", {jit.pos});    w.msg("jdur", {jit.dur});
        w.msg("jdb", {jit.db});      w.msg("jtime", {jit.time});
        w.msg("density", {density}); w.msg("scan", {scan});       w.msg("gain", {level_db});
        w.msg("voices", {static_cast<float>(pool.limit)});
        w.msg("srsync", {sr_sync ? 1.0f : 0.0f});
        if constexpr (!kSpat) {
            w.msg("pan", {par.pan});
            w.msg("jpan", {jit.pan});
        } else {
#ifdef GR_SPAT_GRAIN
            w.msg("azi", {par.azi}); w.msg("el", {par.el}); w.msg("rho", {par.rho});
            w.msg("spread", {par.spread});
            w.msg("jazi", {jit.azi}); w.msg("jel", {jit.el}); w.msg("jrho", {jit.rho});
            w.msg("jspread", {jit.spread});
            w.msg("rotate", {rotate});
#endif
        }
        w.msg("auto", {auto_on ? 1.0f : 0.0f});
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s, argc, argv); }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }

private:
    std::string readDollarZero() {
        t_glist* cnv = canvas();
        if (!cnv) cnv = canvas_getcurrent();
        if (!cnv) return "0";
        t_symbol* z = canvas_realizedollar(cnv, gensym("$0"));
        return z && z->s_name ? z->s_name : "0";
    }

    int ctrlOutlet() const { return hdr.sigoutlets; }

    void emitInfo() {
        auto one = [&](const char* sel, float v) {
            t_atom a;
            SETFLOAT(&a, v);
            outletAnything(ctrlOutlet(), gensym(sel), 1, &a);
        };
        t_atom a[3];
        SETSYMBOL(&a[0], gensym(buffer_name.empty() ? "none" : buffer_name.c_str()));
        SETFLOAT(&a[1], static_cast<float>(last_frames));
        SETFLOAT(&a[2], static_cast<float>(last_bufch));
        outletAnything(ctrlOutlet(), gensym("buffer"), 3, a);
        one("voices", static_cast<float>(active_n.load(std::memory_order_relaxed)));
        one("dropped", static_cast<float>(pool.dropped));
        one("channels", static_cast<float>(split ? hdr.sigoutlets : outputsWanted()));
    }

    // one tick of the clock: re-find the buffer, update the waveform, repaint while grains move
    static void onGuiTick(GrBufGrain* self) {
        gramsci::StateLock lk(self->stateMutex());
        ++self->gui_ticks;
        if (!self->buffer_name.empty() && self->gui_ticks % 5 == 0 && self->src.poll(self)) {     // slow poll of the registry
            self->pk_dirty = true;
            self->announced = false;
        }
        grain::BufferView bv;
        const bool have = self->src.view(bv);
        if (have && (bv.frames != self->pk_frames || bv.nch != self->pk_ch || self->gui_ticks % 40 == 0)) self->pk_dirty = true;
        if (!have && self->pk_frames != -1) self->pk_dirty = true;
        if (self->expanded && (self->pk_dirty || self->pk_cols != self->waveWidth())) {
            self->recomputePeaks();
            self->repaint(gramsci::LAYER_ALL);
        }
        if (have) { self->last_frames = bv.frames; self->last_bufch = bv.nch; self->last_buf_sr = bv.sr; }
        if (!self->announced) {
            self->announced = true;
            if (!self->restoringState()) {
                t_atom a[3];
                SETSYMBOL(&a[0], gensym(self->buffer_name.empty() ? "none" : self->buffer_name.c_str()));
                SETFLOAT(&a[1], static_cast<float>(self->last_frames));
                SETFLOAT(&a[2], static_cast<float>(self->last_bufch));
                self->outletAnything(self->ctrlOutlet(), gensym("buffer"), 3, a);
            }
        }
        const int act = self->active_n.load(std::memory_order_relaxed);
        if (act > 0 || self->drawn_active > 0) {
            self->drawn_active = act;
            if (self->expanded) self->repaint(gramsci::LAYER_MAIN);
        }
#ifdef GR_SPAT_GRAIN
        if (self->scene && self->scene->joined() && self->pub_particles) {
            std::vector<gramsci::scene::Particle> pts;
            pts.reserve(gramsci::scene::kMaxParticles);
            for (const Viz& v : self->viz) {
                if (!v.on) continue;
                const float env = std::sin(3.14159265f * std::clamp(v.ph, 0.0f, 1.0f));
                gramsci::scene::Particle pt{v.azi, v.el, v.rho, std::clamp(0.15f + 0.85f * env, 0.0f, 1.0f)};
                pt.db = v.db; pt.st = v.st; pt.dur = v.dur; pt.pos = v.pos;
                pts.push_back(pt);
                if (static_cast<int>(pts.size()) >= gramsci::scene::kMaxParticles) break;
            }
            if (!pts.empty() || self->last_pub_particles > 0) {
                self->scene->publishParticles(pts);
                self->last_pub_particles = pts.size();
            }
        }
#endif
        clock_delay(self->gui_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }

#ifdef GR_SPAT_GRAIN
    void speakersChanged() {
        eng.rebuild();
        updateGraph();
    }

    // a named layout, or a ring of that many speakers
    bool setLayout(const std::string& name, bool explicitly) {
        std::vector<gramsci::spk::Speaker> list;
        std::string canonical;
        if (!gramsci::spk::layoutByName(name, list, &canonical)) {
            pd_error(&hdr.pd, "%s: unknown layout %s", kObj, name.c_str());
            return false;
        }
        eng.speakers = list;
        eng.route.clear();
        layout_name = canonical.empty() ? name : canonical;
        if (explicitly) spk_explicit = true;
        speakersChanged();
        return true;
    }

    void initScene() {
        gramsci::scene::Callbacks cb;
        cb.getSpeakersPrio = [this]() -> int {
            return spk_explicit ? gramsci::scene::PrioExplicit : gramsci::scene::PrioNone;
        };
        cb.getSpeakers = [this](std::vector<gramsci::spk::Speaker>& out, float& unit, int& subCh) {
            unit = 1.0f;
            subCh = -1;
            out = eng.speakers;
            const auto chans = eng.resolveChannels();
            int r = 0;
            for (auto& s : out)
                if (!s.imaginary && r < static_cast<int>(chans.size())) s.channel = chans[static_cast<size_t>(r++)];
        };
        cb.onSpkFull = [this](const std::vector<gramsci::spk::Speaker>& list, float, int) {
            gramsci::StateLock lk(stateMutex());
            scene_spk = list;
            applySceneSpeakers();
        };
        cb.onSpkOne = [this](int idx, const gramsci::spk::Speaker& s) {
            gramsci::StateLock lk(stateMutex());
            if (idx < 0 || idx >= static_cast<int>(scene_spk.size())) return;
            scene_spk[static_cast<size_t>(idx)] = s;
            applySceneSpeakers();
        };
        scene = new gramsci::scene::Client();
        scene->init(gramsci::scene::Role::Pan, std::move(cb));
        if (!initial_scene.empty()) scene->setScene(initial_scene, canvas(), false);
    }

    // the speakers of the scene replace ours, with the channels it gives them
    void applySceneSpeakers() {
        eng.speakers = scene_spk;
        eng.route.clear();
        std::vector<int> route;
        bool custom = false;
        int r = 0;
        for (const auto& s : eng.speakers) {
            if (s.imaginary) continue;
            const int ch = s.channel >= 0 ? s.channel : r;
            if (s.channel >= 0 && s.channel != r) custom = true;
            route.push_back(ch);
            ++r;
        }
        if (custom) eng.route = std::move(route);
        layout_name = "custom";
        speakersChanged();
        repaint(gramsci::LAYER_ALL);
    }
#endif
};

#ifndef GR_SPAT_GRAIN
extern "C" void setup_gr0x2ebufgrain_tilde(void) {
    GrBufGrain::registerClass("gr.bufgrain~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2ebufgrain0x7e(void) {
    setup_gr0x2ebufgrain_tilde();
}
#else
extern "C" void setup_gr0x2eamb0x2ebufgrain_tilde(void) {
    GrBufGrain::registerClass("gr.amb.bufgrain~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2eamb0x2ebufgrain0x7e(void) {
    setup_gr0x2eamb0x2ebufgrain_tilde();
}
#endif
