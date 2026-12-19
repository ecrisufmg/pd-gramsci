/**
 * @file sustain_tilde.cpp
 * @brief gr.sustain~ and gr.spat.amb.enc.sustain~ (alias gr.sustenc~) - layered sustainer: freeze regions of a buffer
 *        and hold them with overlapping grains in constant-power pairs.
 *
 * [gr.sustain~ <buffer> <channels>]               each channel of the buffer held on its own.
 * [gr.sustain~ @seconds 4 @channels 2]            no buffer: the object records its own input into an internal
 *                                                 ring buffer ($0-sustain-N arrays) and freezes that.
 * [gr.spat.amb.enc.sustain~ <buffer> <order>]     Ambisonics sustainer encoder (@mode encode default): freezes
 *                                                 mono/stereo material and encodes each layer with independent
 *                                                 position/motion, or (@mode bus) holds an Ambisonics bus.
 *
 * v2: layers. @layers N (1..16) independent sustain lines share the buffer; each has its own frozen material,
 * grains, envelope, pitch, gain and (encode mode) position and motion. A message without an index applies to
 * every layer (the v1 behavior); layer <i> <message ...> addresses one layer, mute/solo <i> 0|1 silence it.
 *
 * The buffer: with a name (positional or @buf) the object reads a gr.buf~ or Pd arrays <name>-0... and can also
 * record into them (record/looprec). Without a name the object owns a ring buffer (@seconds x @channels) fed by
 * the signal inlet; record 1 fills it once, looprec 1 keeps the last @seconds forever. at <ms> freezes the point
 * <ms> into the past of the write head.
 *
 * Messages: trig/trigger/bang (freeze and sustain), trig <ms ...> (points, then freeze), next [<ms ...>] (trigger next
 *   free layer), release/off (fade), stop (short fade), retrig <ms>, rel <ms>, at <ms ...>, len <ms>,
 *   grdur/grain <ms>, grmax <ms>, overlap/voices <n>, pick seq|rand, jit <ms>, scan <0..4>, pitch/st <st>,
 *   ratio <r>, glide <ms>, attack <ms> [curve] (or attack <i> <ms>), hold <ms>, curve linear|exp|scurve,
 *   legato 0|1, stopfade <ms>, gain <dB>, mix <0..1>, pitchsync 0|1, env <name>, interp 0|1|2, minf0 <Hz>,
 *   maxf0 <Hz>, seed <n>, layers <n>, record 0|1, looprec 0|1, seconds <s>, channels <n>, clear,
 *   layer <i> <msg ...>, mute/solo <i> 0|1, state [i], reset, dark 0|1, theme <name>;
 *   Ambisonics: ord <0..8>, mode encode|bus|auto, az/el/dist/spread <...>,
 *   motion off|random|cw|ccw|lissajous [freq [azi|rho|el [min max]]], speed <Hz>, range <deg>, center <deg>, phase <0..1>.
 * Outlet 1: state <id 0 idle, 1 sustain, 2 release>, layer <i> state <id> f0 <Hz> pos <ms> grains <n>, f0 <Hz>,
 *   grdur/grain <ms>, pos <ms>, grains <n>, channels <n>, points <n>, sr <Hz>, hop <samples>, grainlen <samples>,
 *   layers <n>, jit <ms>, attack <ms>, rel <ms>, write <ms>, valid <ms>, recording <0|1> (and ord <n>,
 *   mode <name>, spread <0..1>, az <deg> for the Ambisonics object).
 */

#include "gramsci.hpp"
#include "gr_sustain.h"
#include "gr_grain.h"
#include "gr_ordbadge.h"
#include "gr_scene.h"
#include "gr_keymon.h"

#include <atomic>
#include <cstdio>
#include <memory>

namespace sus = gramsci::sustain;
namespace ob = gramsci::ordbadge;
namespace amb = gramsci::amb;

template <bool kAmb>
class GrSustain : public gramsci::Object<GrSustain<kAmb>> {
public:
    using Base = gramsci::Object<GrSustain<kAmb>>;
    using Base::hdr;
    using Base::repaint;
    using Base::stateMutex;
    using Base::width;
    using Base::height;
    using Base::useTheme;
    using Base::createDspOutlets;
    using Base::canvas;
    using PropertyBuilder = typename Base::PropertyBuilder;
    using StateWriter = typename Base::StateWriter;
    using Atoms = typename Base::Atoms;

    static constexpr const char* kName = kAmb ? "gr.amb.sustain~" : "gr.sustain~";
    static constexpr float kHeight = kAmb ? 212.0f : 196.0f;
    static constexpr float kHeaderH = 17.0f;
    static constexpr int kMaxOrd = 8;              // 81 channels

    static constexpr bool editsArguments() { return true; }
    // the panel and the creation arguments are the same fields: save them with the patch by default, so a
    // change made in Properties survives closing and reopening the patch
    static constexpr bool keepsByDefault() { return true; }

    // per-layer parameters (a bare message sets them in every layer)
    sus::Params ly[sus::kMaxLayers];
    sus::Globals gl;
    int nlayers = 8;

    std::string buffer_name, dollar_zero;
    gramsci::grain::BufferSource src;              // external buffer (gr.buf~ or arrays)
    int ord = 3, ord_args = 3;
    int mode = kAmb ? 1 : 0;                       // !kAmb: 0 mix, 1 layers; kAmb: 0 bus, 1 encode, 2 auto, 3 layers
    int spat_mode = 0;                             // kAmb: 0 internal (publishes to scene), 1 external (driven by scene)
    bool next_circ = false;                        // false: first free from 0; true: circular round-robin
    bool pub_particles = true;
    size_t last_pub_particles = 0;
    std::unique_ptr<gramsci::scene::Client> scene_;
    gramsci::scene::LinkSync link_sync_;
    std::string initial_scene;
    struct SceneCache {
        float az = 0.0f, el = 0.0f, dist = 1.0f, spread = 0.2f;
        bool active = false;
        bool init = false;
    } sc_cache[sus::kMaxLayers];
    bool sc_full_dirty = true;
    ob::Menu menu;
    int channels_arg = 0;

    // internal ring buffer ($0-sustain-N arrays, owned by this object)
    float seconds = 4.0f;
    std::vector<t_garray*> int_ga;
    std::vector<t_symbol*> int_names;
    std::shared_ptr<gramsci::buffer::Node> int_node;
    std::string int_prefix;
    int int_frames = 0;
    std::atomic<uint32_t> wpos{0};                 // write head (frames); also used recording an external buffer
    std::atomic<bool> wrapped{false};
    std::atomic<bool> recording{false};
    std::atomic<bool> looprec{false};

    // look
    bool dark = true;
    gramsci::Color c_bg, c_border, c_text, c_dim, c_accent, c_graph, c_meter, c_clip, c_header, c_warn;

    // DSP
    double sr = 48000.0;
    int block = 64, nch = 2;
    t_sample* in_vec = nullptr;
    int in_ch = 1;
    t_sample* out_vec = nullptr;
    sus::Engine eng[sus::kMaxLayers];
    sus::Capture* active[sus::kMaxLayers] = {};
    sus::Capture* staged[sus::kMaxLayers] = {};
    std::atomic<sus::Capture*> pending[sus::kMaxLayers];
    std::atomic<sus::Capture*> retired[16] = {};
    std::atomic<uint32_t> want_release{0}, want_stop{0}, want_clear{0}, staged_busy{0};   // one bit per layer
    int next_cursor_ = -1;
    std::vector<int> trig_history_;
    std::atomic<float> peak{0.0f};
    float shown_peak = 0.0f;
    int shown_channels = -1;
    int shown_grains = -1;
    int shown_states[sus::kMaxLayers];
    std::vector<float> scratch;                    // one layer's block, nch * block

    enum DragMode {
        DragNone = 0,
        DragGlobalAtk,
        DragGlobalJit,
        DragGlobalRel,
        DragGlobalGr,
        DragGlobalAz,
        DragGlobalEl,
        DragGlobalRho,
        DragLayerAtk,
        DragLayerRel,
        DragLayerAz,
        DragLayerEl,
        DragLayerRho,
        DragLayerGr,
        DragLayerJit,
        DragLayerPitch
    };
    DragMode drag_mode_ = DragNone;
    int drag_layer_ = 0;
    float drag_y0_ = 0.0f;
    float drag_v0_ = 0.0f;
    float drag_x0_ = 0.0f;
    bool potential_drag_ = false;
    bool dragging_ = false;
    bool shift_down_ = false;
    double last_press_t_ = -1e9;
    int last_press_mode_ = DragNone;
    int last_press_layer_ = -1;
    int scroll_row_ = 0;
    bool drag_scroll_ = false;

    // inline typing (gr.numbox style)
    enum { KEY = 100, KEYNAME = 101, LUAKEYS = 102, HASH = 1 };
    bool typing_ = false;
    bool replace_on_type_ = false;
    int edit_mode_ = DragNone;
    int edit_layer_ = 0;
    std::string edit_buf_;
    t_clock* key_clock_ = nullptr;
    bool keymon_on_ = false;
    bool shift_key_ = false;
    bool key_consumed_ = false;
    int echo_route_ = 0;
    int echo_code_ = 0;
    double echo_time_ = -1.0;
    bool echo_used_ = false;

    t_clock* gui_clock = nullptr;
    t_clock* scene_clock = nullptr;
    t_clock* poll_clock = nullptr;
    t_clock* free_clock = nullptr;

    static constexpr bool followsDefaultTheme() { return true; }

    ~GrSustain() {
        link_sync_.stop();
        stopKeyCapture();
        if (key_clock_) clock_free(key_clock_);
        if (scene_) scene_->shutdown();
        if (gui_clock) clock_free(gui_clock);
        if (scene_clock) clock_free(scene_clock);
        if (poll_clock) clock_free(poll_clock);
        if (free_clock) clock_free(free_clock);
        for (int i = 0; i < sus::kMaxLayers; ++i) delete pending[i].exchange(nullptr);
        for (auto& r : retired) delete r.exchange(nullptr);
        for (int i = 0; i < sus::kMaxLayers; ++i) {
            delete active[i];
            delete staged[i];
        }
        if (int_node) gramsci::buffer::releaseNode(int_node);
        src.release(this);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;
        c_border = t.border;
        c_text = t.text;
        c_dim = t.textDim;
        c_accent = t.led;
        c_graph = t.graph;
        c_meter = t.vu;
        c_clip = t.rec;
        c_header = t.surface;
        c_warn = t.rec;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        buffer_name = p.getString("buffer buf name", p.getPositionalString(0, ""));
        sus::Params d;                             // creation defaults, copied into every layer
        const bool has_sec = p.has("seconds") || p.has("secs");
        seconds = std::clamp(p.getFloat("seconds secs", 4.0f), 0.1f, 600.0f);
        if (!has_sec && p.has("grmax"))
            seconds = std::clamp(p.getFloat("grmax", 4000.0f) * 0.001f, 0.1f, 600.0f);
        d.grain_ms = d.len_ms = std::clamp(p.getFloat("grdur grain len", 100.0f), 20.0f, 600000.0f);
        d.pick_rand = p.getString("pick", "seq") == "rand";
        d.jit_ms = std::clamp(p.getFloat("jit jitms jitter", 10.0f), 0.0f, 60000.0f);
        d.scan = std::clamp(p.getFloat("scan", 0.0f), 0.0f, 4.0f);
        d.pitch_st = std::clamp(p.getFloat("pitch st semitones", 0.0f), -48.0f, 48.0f);
        d.glide_ms = std::clamp(p.getFloat("glide", 25.0f), 0.0f, 5000.0f);
        d.attack_ms = std::clamp(p.getFloat("attack attackms", 20.0f), 0.0f, 60000.0f);
        d.release_ms = std::clamp(p.getFloat("rel release releasems", 50.0f), 1.0f, 60000.0f);
        d.hold_ms = std::clamp(p.getFloat("hold", 0.0f), 0.0f, 600000.0f);
        d.stopfade_ms = std::clamp(p.getFloat("stopfade", 5.0f), 0.5f, 1000.0f);
        d.retrig_ms = std::clamp(p.getFloat("retrig", 100.0f), 0.0f, 10000.0f);
        d.gain_db = std::clamp(p.getFloat("gain", 0.0f), -60.0f, 24.0f);
        d.mix = std::clamp(p.getFloat("mix", 1.0f), 0.0f, 1.0f);
        d.voices = std::clamp(static_cast<int>(p.getFloat("overlap voices", 4.0f)), 2, 16);
        d.pitchsync = p.getBool("pitchsync", false);
        d.interp = std::clamp(static_cast<int>(p.getFloat("interp", 2.0f)), 0, 2);
        d.sr_comp = p.getBool("srcomp srsync", true);
        d.legato = p.getBool("legato", false);
        {
            const int c = sus::curveFromName(p.getString("curve", "linear"));
            d.curve = c >= 0 ? c : sus::kCurveLin;
        }
        if (const int e = gramsci::grain::envFromName(p.getString("env", "hann")); e >= 0) d.env = e;
        if (const auto vals = p.getValues("at"); !vals.empty()) {
            d.npoints = std::min<int>(static_cast<int>(vals.size()), sus::kMaxAt);
            for (int i = 0; i < d.npoints; ++i) d.at_ms[i] = std::max(0.0f, vals[static_cast<size_t>(i)].f);
        }
        gl.minf0 = std::clamp(p.getFloat("minf0", 55.0f), 30.0f, 400.0f);
        gl.maxf0 = std::clamp(p.getFloat("maxf0", 1200.0f), gl.minf0 + 20.0f, 2000.0f);
        gl.seed = std::clamp(static_cast<int>(p.getFloat("seed", 12345.0f)), 1, 1000000);
        for (int i = 0; i < sus::kMaxLayers; ++i) ly[i] = d;

        nlayers = std::clamp(static_cast<int>(p.getFloat("layers", 8.0f)), 1, sus::kMaxLayers);
        next_circ = p.getBool("nextcirc", false);
        // seconds is already resolved above alongside grmax
        looprec.store(p.getBool("looprec", false));

        sr = std::max(1.0f, sys_getsr());
        dark = p.getBool("dark", true) && !p.getBool("light", false);
        useTheme(p);

        ord = std::clamp(static_cast<int>(p.getFloat("ord order", p.getPositionalFloat(1, 3.0f))), 0, kMaxOrd);
        ord_args = ord;
        if constexpr (kAmb) {
            const std::string m = p.getString("mode", "encode");
            mode = m == "bus" ? 0 : (m == "auto" ? 2 : (m == "layers" ? 3 : 1));
            const std::string sp = p.getString("spat", "internal");
            spat_mode = (sp == "external" || sp == "ext" || sp == "scene") ? 1 : 0;
            pub_particles = p.getBool("particles", true);
            initial_scene = p.getString("scene", "");
            if (initial_scene == "none" || initial_scene == "-") initial_scene.clear();
            const auto mvals = p.getValues("motion");
            for (int i = 0; i < sus::kMaxLayers; ++i) {
                ly[i].az = std::clamp(p.getFloat("az azi azimuth", 0.0f), -360.0f, 360.0f);
                ly[i].el = std::clamp(p.getFloat("el elev elevation", 0.0f), -89.0f, 89.0f);
                ly[i].dist = std::clamp(p.getFloat("dist distance rho", 1.0f), 0.0f, 100.0f);
                ly[i].spread = std::clamp(p.getFloat("spread", 0.2f), 0.0f, 1.0f);
                if (!mvals.empty()) applyMotionValues(ly[i], mvals);
                if (p.has("speed")) ly[i].speed = std::clamp(p.getFloat("speed", 0.1f), 0.001f, 100.0f);
                if (p.has("range") || p.has("center")) {
                    ly[i].range = std::clamp(p.getFloat("range", ly[i].range), 0.0f, 720.0f);
                    ly[i].center = std::clamp(p.getFloat("center", ly[i].center), -360.0f, 360.0f);
                    ly[i].motion_min = ly[i].center - 0.5f * ly[i].range;
                    ly[i].motion_max = ly[i].center + 0.5f * ly[i].range;
                }
                ly[i].phase = std::clamp(p.getFloat("phase", 0.0f), 0.0f, 1.0f);
            }
        } else {
            const std::string m = p.getString("mode", "mix");
            mode = (m == "layers") ? 1 : 0;
        }
        channels_arg = std::clamp(
            static_cast<int>(p.getFloat("channels", kAmb ? 0.0f : p.getPositionalFloat(1, 0.0f))), 0,
            sus::kMaxBufCh);
        if constexpr (kAmb) {
            nch = (mode == 3) ? nlayers : amb::channelsForOrder(ord);
        } else {
            nch = (mode == 1) ? nlayers : channels_arg;
        }

        createDspOutlets(1, 1);
        hdr.inlets = 1;
        const float def_h = 68.0f + static_cast<float>(std::min(nlayers, 8)) * 18.0f;
        this->setResizable(true, kAmb ? 300 : 240, kAmb ? 48 : 44, false);
        this->setSize(std::max(kAmb ? 300.0f : 240.0f, p.getFloat("width w", kAmb ? 430.0f : 330.0f)),
                      std::max(kAmb ? 48.0f : 44.0f, p.getFloat("height h", def_h)));
        this->setGuiFps(20.0f);

        dollar_zero = this->readDollarZero();
        if (!buffer_name.empty()) src.resolve(buffer_name, dollar_zero, this);
        if (!kAmb && mode == 0 && nch <= 0) nch = src.channels() > 0 ? std::min(src.channels(), sus::kMaxBufCh) : 2;
        if (kAmb && mode == 3) nch = nlayers;
        else if (!kAmb && mode == 1) nch = nlayers;
        nch = std::clamp(nch, 1, kAmb ? std::max(amb::channelsForOrder(kMaxOrd), sus::kMaxLayers) : sus::kMaxBufCh);
        if (buffer_name.empty()) ensureInternalBuffer();
        if (p.getBool("record rec", false) || looprec.load()) recording.store(true);
        if constexpr (kAmb) {
            setupScene();
            if (scene_ && hdr.outlets >= 2)
                link_sync_.start(&hdr.pd, canvas(), 1, hdr.out[1], scene_.get(), [this]() {
                    sc_full_dirty = true;
                    syncScene();
                });
        }

        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrSustain::onGuiTick));
        if constexpr (kAmb) scene_clock = clock_new(this, reinterpret_cast<t_method>(&GrSustain::onSceneTick));
        poll_clock = clock_new(this, reinterpret_cast<t_method>(&GrSustain::onPollTick));
        free_clock = clock_new(this, reinterpret_cast<t_method>(&GrSustain::onFreeTick));
        key_clock_ = clock_new(this, reinterpret_cast<t_method>(&GrSustain::onKeyPoll));
        this->bindExtra("#key", KEY);
        this->bindExtra("#keyname", KEYNAME);
        this->bindExtra("luakeys", LUAKEYS);
        clock_delay(gui_clock, 50.0);
        if constexpr (kAmb) clock_delay(scene_clock, 25.0);
        clock_delay(poll_clock, 400.0);
        clock_delay(free_clock, 2000.0);
    }

    // ------------------------------------------------------------------ the internal ring buffer
    bool internal() const { return buffer_name.empty(); }

    int internalChannels() const {
        return std::clamp(channels_arg > 0 ? channels_arg : (kAmb ? std::clamp(in_ch, 1, 2) : 2), 1, sus::kMaxBufCh);
    }

    t_garray* createArray(t_symbol* sym, int size) {
        if (!sym || !sym->s_name || !sym->s_name[0]) return nullptr;
        if (t_garray* ga = findArray(sym)) {
            int n = 0;
            t_word* v = nullptr;
            if (garray_getfloatwords(ga, &n, &v) && n != size) {
                garray_resize_long(ga, size);   // left over from a previous life, in the old size
                garray_redraw(ga);
            }
            return ga;
        }
        t_glist* cnv = canvas();
        if (!cnv) cnv = canvas_getcurrent();
        t_glist* glc = reinterpret_cast<t_glist*>(pd_new(canvas_class));
        if (!glc) return nullptr;
        glist_init(glc);
        glc->gl_owner = cnv;
        glc->gl_name = sym;
        glc->gl_x1 = 0;
        glc->gl_x2 = static_cast<t_float>(size > 1 ? size - 1 : 1);
        glc->gl_y1 = 1.0f;
        glc->gl_y2 = -1.0f;
        return graph_array(glc, sym, &s_float, static_cast<t_float>(size), 0);
    }

    static t_garray* findArray(t_symbol* sym) {
        if (!sym || !sym->s_name || !sym->s_name[0]) return nullptr;
        return reinterpret_cast<t_garray*>(pd_findbyclass(sym, garray_class));
    }

    // Pd thread with the DSP suspended (setup, dspSetup): (re)builds the arrays when the layout changed
    void ensureInternalBuffer() {
        if (!internal()) return;
        const int want_ch = internalChannels();
        const int want_frames = std::max(1024, static_cast<int>(std::lround(seconds * sr)));
        if (!int_ga.empty() && static_cast<int>(int_ga.size()) == want_ch && int_frames == want_frames) return;
        if (static_cast<int>(int_ga.size()) != want_ch && !int_ga.empty()) {
            // the channel count changed: drop the key and take a fresh one, so no stale reader keeps the old layout
            if (int_node) { gramsci::buffer::releaseNode(int_node); int_node.reset(); }
            int_prefix.clear();
            int_ga.clear();
        }
        if (int_prefix.empty()) {
            // first free key: a live gr.buf~ or another sustain of this patch owns the ones that are taken
            for (int k = 0;; ++k) {
                std::string key = dollar_zero + "-sustain" + (k > 0 ? std::to_string(k) : "");
                auto node = gramsci::buffer::findNode(key);
                if (node && node->alive.load()) continue;
                int_prefix = key;
                int_node = gramsci::buffer::publishNode(key);
                break;
            }
        }
        int_ga.assign(static_cast<size_t>(want_ch), nullptr);
        int_names.assign(static_cast<size_t>(want_ch), nullptr);
        for (int c = 0; c < want_ch; ++c) {
            t_symbol* sym = gensym((int_prefix + "-" + std::to_string(c)).c_str());
            t_garray* ga = createArray(sym, want_frames);
            int_ga[static_cast<size_t>(c)] = ga;
            int_names[static_cast<size_t>(c)] = sym;
            if (ga) garray_usedindsp(ga);
        }
        int_frames = want_frames;
        if (int_node) int_node->publish(int_names, int_frames, static_cast<float>(sr));
        wpos.store(0);
        wrapped.store(false);
    }

    void clearInternal() {
        for (auto* ga : int_ga) {
            if (!ga) continue;
            int n = 0;
            t_word* v = nullptr;
            if (garray_getfloatwords(ga, &n, &v) && v)
                for (int i = 0; i < n; ++i) v[i].w_float = 0.0f;
            garray_redraw(ga);
        }
        wpos.store(0);
        wrapped.store(false);
    }

    // the buffer the grains read: the internal arrays, or the named gr.buf~/arrays
    bool sourceView(gramsci::grain::BufferView& bv) {
        if (internal()) {
            if (int_ga.empty() || !int_ga[0]) return false;
            bv.nch = 0;
            bv.frames = int_frames;
            bv.sr = static_cast<float>(sr);
            for (size_t c = 0; c < int_ga.size(); ++c) {
                const gramsci::buffer::Chan ch = gramsci::buffer::chanOf(int_ga[c]);
                if (!ch.v) break;
                bv.vec[bv.nch++] = ch.v;
                bv.frames = std::min(bv.frames, ch.n);
            }
            return bv.nch > 0 && bv.frames >= 16;
        }
        return src.view(bv);
    }

    // the frame the ruler is at now (the write head); without recording, the end of the buffer
    long writeHead(const gramsci::grain::BufferView& bv) {
        if (internal()) return static_cast<long>(wpos.load(std::memory_order_relaxed));
        if (auto node = src.node()) return static_cast<long>(node->write_pos.load(std::memory_order_relaxed));
        if (recording.load(std::memory_order_relaxed) || wpos.load(std::memory_order_relaxed) > 0)
            return static_cast<long>(wpos.load(std::memory_order_relaxed));
        return bv.frames;
    }

    // milliseconds of recorded material available for an `at` into the past
    float validMs(const gramsci::grain::BufferView& bv) {
        const float bsr = bv.sr > 0.0f ? bv.sr : static_cast<float>(sr);
        if (internal() || recording.load(std::memory_order_relaxed)) {
            const float fr = wrapped.load(std::memory_order_relaxed)
                                 ? static_cast<float>(bv.frames)
                                 : static_cast<float>(wpos.load(std::memory_order_relaxed));
            return 1000.0f * fr / bsr;
        }
        if (auto node = src.node()) {
            const bool wr = node->write_wrapped.load(std::memory_order_relaxed);
            const uint32_t wp = node->write_pos.load(std::memory_order_relaxed);
            return 1000.0f * (wr ? static_cast<float>(bv.frames) : static_cast<float>(wp)) / bsr;
        }
        return 1000.0f * static_cast<float>(bv.frames) / bsr;
    }

    // ------------------------------------------------------------------ recording (audio thread)
    void recordBlock(int n) {
        if (!recording.load(std::memory_order_relaxed) || !in_vec) return;
        gramsci::grain::BufferView bv;
        if (!sourceView(bv)) return;
        const int nc = std::min(in_ch, bv.nch);
        uint32_t p = wpos.load(std::memory_order_relaxed);
        uint32_t written = 0;
        bool wrap = false;
        const bool circ = looprec.load(std::memory_order_relaxed);
        if (p >= static_cast<uint32_t>(bv.frames)) {
            // the previous block ended exactly at the end of the ring: the wrap happened between blocks
            p = 0;
            wrap = circ;
        }
        for (int i = 0; i < n; ++i) {
            if (p >= static_cast<uint32_t>(bv.frames)) {
                if (circ) { p = 0; wrap = true; }
                else break;
            }
            for (int c = 0; c < bv.nch; ++c) {
                // the object owns the write head of this buffer (internal arrays, or claimed on the node)
                t_word* v = const_cast<t_word*>(bv.vec[c]);
                v[p].w_float = c < nc ? in_vec[static_cast<size_t>(c) * static_cast<size_t>(n) +
                                               static_cast<size_t>(i)]
                                      : 0.0f;
            }
            ++p;
            ++written;
        }
        if (wrap) wrapped.store(true, std::memory_order_relaxed);
        wpos.store(p, std::memory_order_release);
        if (auto node = internal() ? int_node : src.node()) node->advanceWrite(p, written, wrap);
        if (!circ && (written < static_cast<uint32_t>(n) || p >= static_cast<uint32_t>(bv.frames))) {
            recording.store(false, std::memory_order_release);
            if (auto node = internal() ? int_node : src.node()) node->releaseWriter(this);
        }
    }

    void actRecord(bool on, bool loop) {
        if (on) {
            gramsci::grain::BufferView bv;
            if (!sourceView(bv)) {
                post("[%s] cannot record: no buffer yet (the mode stays on; record again when it exists)", kName);
                return;
            }
            if (!internal()) {
                src.poll(this);
                if (auto node = src.node()) {
                    if (!node->claimWriter(this)) {
                        pd_error(&hdr.pd, "[%s] buffer '%s' is already being recorded by another object", kName,
                                 buffer_name.c_str());
                        return;
                    }
                    node->write_wrapped.store(false);
                }
            }
            looprec.store(loop);
            wpos.store(0);
            wrapped.store(false);
            recording.store(true, std::memory_order_release);
        } else {
            recording.store(false, std::memory_order_release);
            if (auto node = internal() ? int_node : src.node()) node->releaseWriter(this);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0;
        block = sp[0]->s_n;
        in_vec = sp[0]->s_vec;
        in_ch = std::max(1, static_cast<int>(sp[0]->s_nchans));
        if (internal()) ensureInternalBuffer();
        else src.poll(this);
        const bool layers_out = (!kAmb && mode == 1) || (kAmb && mode == 3);
        if (layers_out) nch = nlayers;
        else if (kAmb) nch = amb::channelsForOrder(ord);
        else if (internal()) nch = internalChannels();
        else nch = channels_arg > 0 ? channels_arg
                                    : (src.channels() > 0 ? std::min(src.channels(), sus::kMaxBufCh) : 2);
        nch = std::clamp(nch, 1, kAmb ? std::max(amb::channelsForOrder(kMaxOrd), sus::kMaxLayers) : sus::kMaxBufCh);
        signal_setmultiout(&sp[1], nch);
        out_vec = sp[1]->s_vec;
        const bool enc = kAmb && mode == 1;
        const int scratch_ch = layers_out ? std::max(nch, 8) : nch;
        for (int i = 0; i < sus::kMaxLayers; ++i) {
            const bool fresh_pool = (eng[i].state() == sus::Engine::kIdle && eng[i].activeGrains() == 0);
            eng[i].init(sr, (enc || layers_out) ? 2 : nch);
            if (fresh_pool) eng[i].setSeed(gl.seed + i * 7919);
        }
        scratch.assign(static_cast<size_t>(scratch_ch) * static_cast<size_t>(block), 0.0f);
        dsp_add(&GrSustain::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrSustain*>(w[1])->perform();
        return w + 2;
    }

    void retire(sus::Capture* old) {
        if (!old) return;
        for (auto& r : retired) {
            sus::Capture* expected = nullptr;
            if (r.compare_exchange_strong(expected, old)) return;
        }
        // all the slots are busy: leak it rather than deleting on the audio thread
    }

    void perform() {
        recordBlock(block);
        const uint32_t rel = want_release.exchange(0);
        const uint32_t sto = want_stop.exchange(0);
        const uint32_t clr = want_clear.exchange(0);
        for (int i = 0; i < nlayers; ++i) {
            if (sus::Capture* fresh = pending[i].exchange(nullptr)) {
                if (eng[i].state() != sus::Engine::kIdle && !ly[i].legato && ly[i].retrig_ms > 0.0f) {
                    if (staged[i]) retire(staged[i]);
                    staged[i] = fresh;
                    staged_busy.fetch_or(1u << i, std::memory_order_relaxed);
                    eng[i].retrigReleaseRequest(ly[i].retrig_ms);
                } else {
                    if (staged[i]) {
                        retire(staged[i]);
                        staged[i] = nullptr;
                    }
                    staged_busy.fetch_and(~(1u << i), std::memory_order_relaxed);
                    sus::Capture* old = active[i];
                    active[i] = fresh;
                    eng[i].restartRequest();
                    retire(old);
                }
            }
            if (clr & (1u << i)) {
                eng[i].reset();
                retire(active[i]);
                active[i] = nullptr;
                if (staged[i]) {
                    retire(staged[i]);
                    staged[i] = nullptr;
                }
                staged_busy.fetch_and(~(1u << i), std::memory_order_relaxed);
            }
            if (sto & (1u << i)) {
                if (staged[i]) {
                    retire(staged[i]);
                    staged[i] = nullptr;
                }
                staged_busy.fetch_and(~(1u << i), std::memory_order_relaxed);
                eng[i].stopRequest();
            }
            if (rel & (1u << i)) {
                if (staged[i]) {
                    retire(staged[i]);
                    staged[i] = nullptr;
                }
                staged_busy.fetch_and(~(1u << i), std::memory_order_relaxed);
                eng[i].releaseRequest();
            }
        }

        const int n = block;
        if (nch <= 0 || !out_vec) return;
        float* outs[gramsci::grain::kMaxOut];
        const int use = std::min(nch, gramsci::grain::kMaxOut);
        for (int c = 0; c < use; ++c) outs[c] = out_vec + static_cast<size_t>(c) * static_cast<size_t>(n);
        for (int c = 0; c < use; ++c) std::fill(outs[c], outs[c] + n, 0.0f);

        bool any_solo = false;
        for (int i = 0; i < nlayers; ++i) any_solo = any_solo || ly[i].solo;

        const bool layers_out = (!kAmb && mode == 1) || (kAmb && mode == 3);
        sus::Engine::Spatial spatial;
        spatial.mode = kAmb ? (mode == 3 ? 0 : mode) : 0;
        spatial.order = ord;
        spatial.external_spat = (spat_mode == 1);

        const int scratch_ch = std::min(gramsci::grain::kMaxOut,
                                        std::max(use, static_cast<int>(scratch.size() / static_cast<size_t>(std::max(1, n)))));
        float* sc[gramsci::grain::kMaxOut];
        for (int c = 0; c < scratch_ch; ++c)
            sc[c] = scratch.data() + static_cast<size_t>(c) * static_cast<size_t>(n);
        gramsci::grain::BufferView src_bv{};
        const bool has_src = sourceView(src_bv);
        for (int i = 0; i < nlayers; ++i) {
            const int rch = layers_out ? std::min(scratch_ch, active[i] ? std::max(1, active[i]->nch) : 1) : use;
            const bool wrote = eng[i].render(sc, rch, n, has_src ? &src_bv : nullptr, active[i], ly[i], sr,
                                             (kAmb && !layers_out) ? &spatial : nullptr);
            if (staged[i] && eng[i].state() == sus::Engine::kIdle) {
                sus::Capture* old = active[i];
                active[i] = staged[i];
                staged[i] = nullptr;
                staged_busy.fetch_and(~(1u << i), std::memory_order_relaxed);
                eng[i].restartRequest();
                retire(old);
            }
            if (!wrote) continue;
            const bool audible = !ly[i].mute && (!any_solo || ly[i].solo);
            if (!audible) continue;
            if (layers_out) {
                if (i < use) {
                    float* o = outs[i];
                    const float inv = 1.0f / static_cast<float>(std::max(1, rch));
                    for (int c = 0; c < rch; ++c) {
                        const float* s = sc[c];
                        for (int k = 0; k < n; ++k) o[k] += s[k] * inv;
                    }
                }
            } else {
                for (int c = 0; c < use; ++c) {
                    const float* s = sc[c];
                    float* o = outs[c];
                    for (int k = 0; k < n; ++k) o[k] += s[k];
                }
            }
        }
        float pk = 0.0f;
        for (int c = 0; c < use; ++c)
            for (int i = 0; i < n; ++i) pk = std::max(pk, std::fabs(outs[c][i]));
        if (pk > peak.load(std::memory_order_relaxed)) peak.store(pk, std::memory_order_relaxed);
    }

    // ------------------------------------------------------------------ freeze
    void doTrigger(int layer) {
        gramsci::grain::BufferView bv;
        if (!internal()) {
            src.poll(this);
            if (!src.view(bv)) {
                pd_error(&hdr.pd, "[%s] buffer '%s' not found", kName, buffer_name.c_str());
                return;
            }
        } else if (!sourceView(bv)) {
            pd_error(&hdr.pd, "[%s] the internal buffer is not ready", kName);
            return;
        }
        const long base = writeHead(bv);
        const float valid = validMs(bv);
        const int i0 = layer < 0 ? 0 : layer;
        const int i1 = layer < 0 ? nlayers : layer + 1;
        for (int i = i0; i < i1; ++i) {
            const sus::Params& p = ly[i];
            const long valid_frames = static_cast<long>(std::lround(0.001 * static_cast<double>(valid) *
                                                                    static_cast<double>(bv.sr > 0.0f ? bv.sr : sr)));
            auto* cap = new sus::Capture();
            if (!sus::buildCapture(bv, p, gl, base, *cap, valid_frames > 0 ? valid_frames : -1)) {
                delete cap;
                continue;
            }
            delete pending[i].exchange(cap);
            trig_history_.erase(std::remove(trig_history_.begin(), trig_history_.end(), i), trig_history_.end());
            trig_history_.push_back(i);
        }
        emitState();
        repaint(gramsci::LAYER_ALL);
    }

    void releaseNewest() {
        while (!trig_history_.empty()) {
            const int i = trig_history_.back();
            trig_history_.pop_back();
            if (i >= 0 && i < nlayers && eng[i].state() == sus::Engine::kPlaying) {
                want_release.fetch_or(1u << i);
                return;
            }
        }
        for (int i = nlayers - 1; i >= 0; --i) {
            if (eng[i].state() == sus::Engine::kPlaying) {
                want_release.fetch_or(1u << i);
                return;
            }
        }
    }

    void releaseOldest() {
        while (!trig_history_.empty()) {
            const int i = trig_history_.front();
            trig_history_.erase(trig_history_.begin());
            if (i >= 0 && i < nlayers && eng[i].state() == sus::Engine::kPlaying) {
                want_release.fetch_or(1u << i);
                return;
            }
        }
        for (int i = 0; i < nlayers; ++i) {
            if (eng[i].state() == sus::Engine::kPlaying) {
                want_release.fetch_or(1u << i);
                return;
            }
        }
    }

    int pickNextLayer(bool circular = false) {
        if (nlayers <= 1) {
            next_cursor_ = 0;
            return 0;
        }
        const uint32_t busy_mask = staged_busy.load(std::memory_order_relaxed);
        if (circular) {
            for (int step = 1; step <= nlayers; ++step) {
                const int idx = (next_cursor_ + step) % nlayers;
                if (eng[idx].state() == sus::Engine::kIdle &&
                    pending[idx].load(std::memory_order_relaxed) == nullptr && (busy_mask & (1u << idx)) == 0u) {
                    next_cursor_ = idx;
                    return idx;
                }
            }
            for (int step = 1; step <= nlayers; ++step) {
                const int idx = (next_cursor_ + step) % nlayers;
                if (eng[idx].state() == sus::Engine::kReleasing &&
                    pending[idx].load(std::memory_order_relaxed) == nullptr && (busy_mask & (1u << idx)) == 0u) {
                    next_cursor_ = idx;
                    return idx;
                }
            }
            next_cursor_ = (next_cursor_ + 1) % nlayers;
            return next_cursor_;
        }
        for (int idx = 0; idx < nlayers; ++idx) {
            if (eng[idx].state() == sus::Engine::kIdle && pending[idx].load(std::memory_order_relaxed) == nullptr &&
                (busy_mask & (1u << idx)) == 0u) {
                next_cursor_ = idx;
                return idx;
            }
        }
        for (int idx = 0; idx < nlayers; ++idx) {
            if (eng[idx].state() == sus::Engine::kReleasing &&
                pending[idx].load(std::memory_order_relaxed) == nullptr && (busy_mask & (1u << idx)) == 0u) {
                next_cursor_ = idx;
                return idx;
            }
        }
        next_cursor_ = (next_cursor_ + 1) % nlayers;
        return next_cursor_;
    }

    int totalActiveGrains() const {
        int sum = 0;
        for (int i = 0; i < nlayers; ++i) sum += eng[i].activeGrains();
        return sum;
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { doTrigger(-1); }
    void onFloat(int, float f) { setParam("pitch", 1, &floatAtom(f)); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "trig" || sel == "trigger") {
            if (argc > 0) setAt(-1, argc, argv);
            doTrigger(-1);
            return;
        }
        if (sel == "next") {
            const int i = pickNextLayer(next_circ);
            if (argc > 0) setAt(i, argc, argv);
            doTrigger(i);
            return;
        }
        if (sel == "relnewest" || sel == "relnew" || sel == "releaselast") {
            releaseNewest();
            return;
        }
        if (sel == "reloldest" || sel == "relold") {
            releaseOldest();
            return;
        }
        if (sel == "relall") {
            setParam("release", argc, argv);
            return;
        }
        if (sel == "nextcirc") {
            if (argc == 1 && argv[0].a_type == A_FLOAT) {
                const float v = atom_getfloat(&argv[0]);
                if (v == 0.0f || v == 1.0f) {
                    next_circ = (v != 0.0f);
                    return;
                }
            }
            const int i = pickNextLayer(true);
            if (argc > 0) setAt(i, argc, argv);
            doTrigger(i);
            return;
        }
        if (sel == "layer") {
            layerMessage(argc, argv);
            return;
        }
        if (sel == "state") {
            if (argc > 0 && argv[0].a_type == A_FLOAT)
                emitLayerState(std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, nlayers - 1));
            else
                emitState();
            return;
        }
        if (!setParam(sel, argc, argv)) pd_error(&hdr.pd, "[%s] unknown message: %s", kName, sel.c_str());
    }

    // layer <i> <selector> <args ...>: one layer; layer <i> alone reports it
    void layerMessage(int argc, t_atom* argv) {
        if (argc < 1 || argv[0].a_type != A_FLOAT) {
            pd_error(&hdr.pd, "[%s] layer <index> <message ...>", kName);
            return;
        }
        const int i = static_cast<int>(atom_getfloat(&argv[0]));
        if (i < 0 || i >= nlayers) {
            pd_error(&hdr.pd, "[%s] layer %d out of range (0..%d)", kName, i, nlayers - 1);
            return;
        }
        if (argc < 2) {
            emitLayerState(i);
            return;
        }
        if (argv[1].a_type != A_SYMBOL) {
            pd_error(&hdr.pd, "[%s] layer <index> <message ...>", kName);
            return;
        }
        const std::string sel = argv[1].a_w.w_symbol->s_name;
        const int ac = argc - 2;
        t_atom* av = argv + 2;
        if (sel == "trig" || sel == "trigger") {
            if (ac > 0) setAt(i, ac, av);
            doTrigger(i);
            return;
        }
        if (!setParamLayer(i, sel, ac, av)) pd_error(&hdr.pd, "[%s] unknown layer message: %s", kName, sel.c_str());
    }

    t_atom& floatAtom(float f) {
        SETFLOAT(&scratch_atom_, f);
        return scratch_atom_;
    }

    void setAt(int layer, int argc, t_atom* argv) {
        int n = std::min(argc, sus::kMaxAt);
        if (n <= 0) return;
        const int i0 = layer < 0 ? 0 : layer;
        const int i1 = layer < 0 ? nlayers : layer + 1;
        for (int i = i0; i < i1; ++i) {
            ly[i].npoints = n;
            for (int k = 0; k < n; ++k)
                ly[i].at_ms[k] = std::max(0.0f, atom_getfloat(&argv[k]));
        }
    }

    // a bare message sets every layer (the v1 behavior)
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        if (setParamObject(sel, argc, argv)) return true;
        bool known = true;
        for (int i = 0; i < nlayers; ++i) known = setParamLayer(i, sel, argc, argv) && known;
        if (known) repaint(gramsci::LAYER_ALL);
        return known;
    }

    // object-level messages: recording, layers, mute/solo, order, mode, reset (not per layer)
    bool setParamObject(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        if (sel == "record" || sel == "rec") { actRecord(num(1.0f) != 0.0f, looprec.load()); return true; }
        if (sel == "looprec" || sel == "looprecord") {
            const bool on = num(1.0f) != 0.0f;
            looprec.store(on);
            if (on && !recording.load()) actRecord(true, true);   // if the buffer is missing the mode still stays on
            else if (!on && recording.load()) actRecord(false, false);
            return true;
        }
        if (sel == "minf0") {
            gl.minf0 = std::clamp(num(gl.minf0), 30.0f, 400.0f);
            gl.maxf0 = std::max(gl.maxf0, gl.minf0 + 20.0f);
            return true;
        }
        if (sel == "maxf0") {
            gl.maxf0 = std::clamp(num(gl.maxf0), gl.minf0 + 20.0f, 2000.0f);
            return true;
        }
        if (sel == "seed") {
            gl.seed = std::clamp(static_cast<int>(num(gl.seed)), 1, 1000000);
            for (int i = 0; i < sus::kMaxLayers; ++i) eng[i].setSeed(gl.seed + i * 7919);
            return true;
        }
        if (sel == "mute" || sel == "solo") {
            // mute <i> 0|1 addresses one layer; mute 0|1 (one value) addresses all of them
            if (argc >= 2 && argv[0].a_type == A_FLOAT && argv[1].a_type == A_FLOAT) {
                const int i = std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, nlayers - 1);
                const bool on = atom_getfloat(&argv[1]) != 0.0f;
                if (sel == "mute") ly[i].mute = on;
                else ly[i].solo = on;
            } else {
                const bool on = num(1.0f) != 0.0f;
                for (int i = 0; i < nlayers; ++i) {
                    if (sel == "mute") ly[i].mute = on;
                    else ly[i].solo = on;
                }
            }
            repaint(gramsci::LAYER_ALL);
            return true;
        }
        if ((sel == "attack" || sel == "attackms" || sel == "rel" || sel == "relms" || sel == "releasems" ||
             sel == "release") &&
            argc >= 2 && argv[0].a_type == A_FLOAT && argv[1].a_type == A_FLOAT) {
            // attack/rel <i> <ms> [curve] addresses one layer directly; 1 float sets all layers globally
            const int i = std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, nlayers - 1);
            setParamLayer(i, sel, argc - 1, argv + 1);
            repaint(gramsci::LAYER_ALL);
            return true;
        }
        if (sel == "clear") {
            if (internal()) clearInternal();
            else post("[%s] clear empties the internal buffer; '%s' is external (use the clear of gr.buf~)", kName,
                      buffer_name.c_str());
            repaint(gramsci::LAYER_MAIN);
            return true;
        }
        if (sel == "seconds" || sel == "secs") {
            seconds = std::clamp(num(seconds), 0.1f, 600.0f);
            if (internal() && hdr.canvas) canvas_update_dsp();   // the arrays are rebuilt in dspSetup
            repaint(gramsci::LAYER_ALL);
            return true;
        }
        if (sel == "grmax") {
            return true;
        }
        if (sel == "channels") {
            const int c = std::clamp(static_cast<int>(num(channels_arg)), 0, sus::kMaxBufCh);
            if (c != channels_arg) {
                channels_arg = c;
                if (hdr.canvas) canvas_update_dsp();
            }
            return true;
        }
        if (sel == "buffer" || sel == "buf" || sel == "name") {
            std::string nm;
            if (argc > 0 && argv[0].a_type == A_SYMBOL) nm = argv[0].a_w.w_symbol->s_name;
            if (nm == "off" || nm == "none" || nm == "internal") nm.clear();
            if (nm != buffer_name) {
                actRecord(false, false);
                src.release(this);
                buffer_name = nm;
                if (!internal()) src.resolve(buffer_name, dollar_zero, this);
                if (hdr.canvas) canvas_update_dsp();   // the internal arrays are (re)built in dspSetup
                repaint(gramsci::LAYER_ALL);
            }
            return true;
        }
        if (sel == "layers") {
            const int n = std::clamp(static_cast<int>(num(nlayers)), 1, sus::kMaxLayers);
            if (n != nlayers) {
                nlayers = n;
                sc_full_dirty = true;
                if (hdr.canvas) canvas_update_dsp();
                repaint(gramsci::LAYER_ALL);
            }
            return true;
        }
        if (sel == "nextcirc") {
            next_circ = num(1.0f) != 0.0f;
            return true;
        }
        if (sel == "reset") {
            want_clear.store(0xFFFFFFFFu);
            for (int i = 0; i < sus::kMaxLayers; ++i) delete pending[i].exchange(nullptr);
            return true;
        }
        if (sel == "ord" || sel == "order") {
            const int o = std::clamp(static_cast<int>(num(ord)), 0, kMaxOrd);
            setOrder(o);
            return true;
        }
        if (sel == "mode") {
            if constexpr (kAmb) {
                const int m = gramsci::choiceIndex(argc, argv, {"bus", "encode", "auto", "layers"}, mode);
                if (m != mode) {
                    mode = m;
                    if (hdr.canvas) canvas_update_dsp();
                    repaint(gramsci::LAYER_ALL);
                }
            } else {
                const int m = gramsci::choiceIndex(argc, argv, {"mix", "layers"}, mode);
                if (m != mode) {
                    mode = m;
                    if (hdr.canvas) canvas_update_dsp();
                    repaint(gramsci::LAYER_ALL);
                }
            }
            return true;
        }
        if (sel == "spat") {
            if constexpr (kAmb) {
                const int sp = gramsci::choiceIndex(argc, argv, {"internal", "external"}, spat_mode);
                if (sp != spat_mode) {
                    spat_mode = sp;
                    if (spat_mode == 0) sc_full_dirty = true;
                    repaint(gramsci::LAYER_ALL);
                }
            }
            return true;
        }
        if (sel == "scene") {
            if constexpr (kAmb) {
                std::string nm = argc > 0 ? gramsci::atomsToText(argc, argv) : "none";
                if (nm == "none" || nm == "-") nm.clear();
                if (scene_) {
                    scene_->setScene(nm.empty() ? "none" : nm, hdr.canvas, false);
                    sc_full_dirty = true;
                    last_pub_particles = 0;
                }
            }
            return true;
        }
        if (sel == "particles") {
            if constexpr (kAmb) {
                pub_particles = num(1.0f) != 0.0f;
                if (!pub_particles && last_pub_particles > 0 && scene_ && scene_->joined()) {
                    scene_->publishParticles({});
                    last_pub_particles = 0;
                }
            }
            return true;
        }
        if (sel == "dark") { dark = num(1.0f) != 0.0f; this->clearThemeName(); repaint(gramsci::LAYER_ALL); return true; }
        return false;
    }

    template <typename AtomLike>
    static void applyMotionParsed(sus::Params& pr, const std::vector<AtomLike>& args) {
        if (args.empty()) return;
        int m = -1;
        if (args[0].is_symbol) m = sus::motionFromName(args[0].s);
        else m = std::clamp(static_cast<int>(args[0].f), 0, sus::kMotionCount - 1);
        if (m < 0) return;
        pr.motion = m;
        size_t idx = 1;
        if (idx < args.size() && !args[idx].is_symbol && std::isfinite(args[idx].f)) {
            pr.speed = std::clamp(args[idx].f, 0.001f, 100.0f);
            ++idx;
        }
        if (args.size() == 2 && idx == 2) {
            // Only mode and freq given -> default to azi [-180, 180]
            pr.motion_param = sus::kMotionAzi;
            pr.motion_min = -180.0f;
            pr.motion_max = 180.0f;
            pr.center = 0.0f;
            pr.range = 360.0f;
            return;
        }
        if (idx < args.size() && args[idx].is_symbol) {
            const int mp = sus::motionParamFromName(args[idx].s);
            if (mp >= 0) pr.motion_param = mp;
            ++idx;
            if (idx + 1 < args.size() && !args[idx].is_symbol && !args[idx + 1].is_symbol &&
                std::isfinite(args[idx].f) && std::isfinite(args[idx + 1].f)) {
                pr.motion_min = std::min(args[idx].f, args[idx + 1].f);
                pr.motion_max = std::max(args[idx].f, args[idx + 1].f);
                idx += 2;
                if (idx < args.size() && !args[idx].is_symbol && std::isfinite(args[idx].f)) {
                    pr.motion_ratio = std::clamp(args[idx].f, 0.01f, 32.0f);
                    ++idx;
                }
                if (idx < args.size() && !args[idx].is_symbol && std::isfinite(args[idx].f)) {
                    pr.phase = std::clamp(args[idx].f, 0.0f, 1.0f);
                    ++idx;
                }
            } else if (idx < args.size() && !args[idx].is_symbol && std::isfinite(args[idx].f)) {
                const float span = std::max(0.0f, args[idx].f);
                if (pr.motion_param == sus::kMotionRho) {
                    pr.motion_min = 0.0f;
                    pr.motion_max = span;
                } else {
                    pr.motion_min = -0.5f * span;
                    pr.motion_max = 0.5f * span;
                }
            } else {
                sus::defaultMotionRange(pr.motion_param, pr.motion_min, pr.motion_max);
            }
            pr.center = 0.5f * (pr.motion_min + pr.motion_max);
            pr.range = std::max(0.0f, pr.motion_max - pr.motion_min);
        }
    }

    static void applyMotionValues(sus::Params& pr, const std::vector<gramsci::AtomValue>& vals) {
        applyMotionParsed(pr, vals);
    }

    static void applyMotionAtoms(sus::Params& pr, int argc, t_atom* argv) {
        struct SimpleAtom {
            bool is_symbol = false;
            std::string s;
            float f = 0.0f;
        };
        std::vector<SimpleAtom> args;
        args.reserve(static_cast<size_t>(argc));
        for (int k = 0; k < argc; ++k) {
            SimpleAtom a;
            if (argv[k].a_type == A_SYMBOL) {
                a.is_symbol = true;
                a.s = argv[k].a_w.w_symbol->s_name;
            } else {
                a.f = atom_getfloat(&argv[k]);
            }
            args.push_back(std::move(a));
        }
        applyMotionParsed(pr, args);
    }

    // per-layer parameters and actions
    bool setParamLayer(int i, const std::string& sel, int argc, t_atom* argv) {
        sus::Params& pr = ly[i];
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        auto fin = [](float v, float d) { return std::isfinite(v) ? v : d; };
        if (sel == "at") setAt(i, argc, argv);
        else if (sel == "grdur" || sel == "grain" || sel == "len")
            pr.grain_ms = pr.len_ms = std::clamp(fin(num(pr.grain_ms), pr.grain_ms), 20.0f, 600000.0f);
        else if (sel == "grmax") {
            // grain size is bounded by the source buffer; kept as no-op for old patches
        }
        else if (sel == "pick") pr.pick_rand = gramsci::choiceIndex(argc, argv, {"seq", "rand"}, pr.pick_rand ? 1 : 0) == 1;
        else if (sel == "jit" || sel == "jitms" || sel == "jitter")
            pr.jit_ms = std::clamp(fin(num(pr.jit_ms), pr.jit_ms), 0.0f, 60000.0f);
        else if (sel == "scan") pr.scan = std::clamp(fin(num(pr.scan), pr.scan), 0.0f, 4.0f);
        else if (sel == "pitch" || sel == "st" || sel == "semitones")
            pr.pitch_st = std::clamp(fin(num(pr.pitch_st), pr.pitch_st), -48.0f, 48.0f);
        else if (sel == "cents") pr.pitch_st = std::clamp(pr.pitch_st + fin(num(0.0f), 0.0f) / 100.0f, -48.0f, 48.0f);
        else if (sel == "ratio") {
            const float r = std::clamp(fin(num(1.0f), 1.0f), 0.0625f, 16.0f);
            pr.pitch_st = std::clamp(12.0f * std::log2(r), -48.0f, 48.0f);
        }
        else if (sel == "glide") pr.glide_ms = std::clamp(fin(num(pr.glide_ms), pr.glide_ms), 0.0f, 5000.0f);
        else if (sel == "attack" || sel == "attackms") {
            pr.attack_ms = std::clamp(fin(num(pr.attack_ms), pr.attack_ms), 0.0f, 60000.0f);
            if (argc > 1 && argv[1].a_type == A_SYMBOL) {
                const int c = sus::curveFromName(argv[1].a_w.w_symbol->s_name);
                if (c >= 0) pr.curve = c;
            }
        }
        else if (sel == "rel" || sel == "relms" || sel == "releasems" || (sel == "release" && argc > 0)) {
            pr.release_ms = std::clamp(fin(num(pr.release_ms), pr.release_ms), 1.0f, 60000.0f);
            if (argc > 1 && argv[1].a_type == A_SYMBOL) {
                const int c = sus::curveFromName(argv[1].a_w.w_symbol->s_name);
                if (c >= 0) pr.curve = c;
            }
        }
        else if (sel == "release" || sel == "off") want_release.fetch_or(1u << i);
        else if (sel == "stop") want_stop.fetch_or(1u << i);
        else if (sel == "hold") pr.hold_ms = std::clamp(fin(num(pr.hold_ms), pr.hold_ms), 0.0f, 600000.0f);
        else if (sel == "stopfade") pr.stopfade_ms = std::clamp(fin(num(pr.stopfade_ms), pr.stopfade_ms), 0.5f, 1000.0f);
        else if (sel == "retrig") pr.retrig_ms = std::clamp(fin(num(pr.retrig_ms), pr.retrig_ms), 0.0f, 10000.0f);
        else if (sel == "curve") {
            int c = -1;
            if (argc > 0 && argv[0].a_type == A_SYMBOL) c = sus::curveFromName(argv[0].a_w.w_symbol->s_name);
            else if (argc > 0 && argv[0].a_type == A_FLOAT)
                c = std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, sus::kCurveCount - 1);
            if (c >= 0) pr.curve = c;
        }
        else if (sel == "legato") pr.legato = num(1.0f) != 0.0f;
        else if (sel == "gain") pr.gain_db = std::clamp(fin(num(pr.gain_db), pr.gain_db), -60.0f, 24.0f);
        else if (sel == "mix") pr.mix = std::clamp(fin(num(pr.mix), pr.mix), 0.0f, 1.0f);
        else if (sel == "voices" || sel == "overlap") pr.voices = std::clamp(static_cast<int>(num(pr.voices)), 2, 16);
        else if (sel == "pitchsync") pr.pitchsync = num(1.0f) != 0.0f;
        else if (sel == "interp") pr.interp = std::clamp(static_cast<int>(num(pr.interp)), 0, 2);
        else if (sel == "srcomp" || sel == "srsync") pr.sr_comp = (argc == 0) ? !pr.sr_comp : (num(0.0f) != 0.0f);
        else if (sel == "mute") pr.mute = num(1.0f) != 0.0f;
        else if (sel == "solo") pr.solo = num(1.0f) != 0.0f;
        else if (sel == "env") {
            if (argc > 0 && argv[0].a_type == A_SYMBOL) {
                const int e = gramsci::grain::envFromName(argv[0].a_w.w_symbol->s_name);
                if (e >= 0) pr.env = e;
            } else if (argc > 0 && argv[0].a_type == A_FLOAT) {
                pr.env = std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, gramsci::grain::kEnvCount - 1);
            }
        }
        else if constexpr (kAmb) {
            if (sel == "az" || sel == "azi" || sel == "azimuth") pr.az = std::clamp(fin(num(pr.az), pr.az), -360.0f, 360.0f);
            else if (sel == "el" || sel == "elev" || sel == "elevation") pr.el = std::clamp(fin(num(pr.el), pr.el), -89.0f, 89.0f);
            else if (sel == "dist" || sel == "distance" || sel == "rho") pr.dist = std::clamp(fin(num(pr.dist), pr.dist), 0.0f, 100.0f);
            else if (sel == "spread") pr.spread = std::clamp(fin(num(pr.spread), pr.spread), 0.0f, 1.0f);
            else if (sel == "motion") {
                applyMotionAtoms(pr, argc, argv);
            }
            else if (sel == "motionparam") {
                int mp = -1;
                if (argc > 0 && argv[0].a_type == A_SYMBOL) mp = sus::motionParamFromName(argv[0].a_w.w_symbol->s_name);
                else if (argc > 0 && argv[0].a_type == A_FLOAT)
                    mp = std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, sus::kMotionParamCount - 1);
                if (mp >= 0) {
                    pr.motion_param = mp;
                    sus::defaultMotionRange(mp, pr.motion_min, pr.motion_max);
                    pr.center = 0.5f * (pr.motion_min + pr.motion_max);
                    pr.range = std::max(0.0f, pr.motion_max - pr.motion_min);
                }
            }
            else if (sel == "motionmin") {
                pr.motion_min = fin(num(pr.motion_min), pr.motion_min);
                if (pr.motion_min > pr.motion_max) std::swap(pr.motion_min, pr.motion_max);
                pr.center = 0.5f * (pr.motion_min + pr.motion_max);
                pr.range = std::max(0.0f, pr.motion_max - pr.motion_min);
            }
            else if (sel == "motionmax") {
                pr.motion_max = fin(num(pr.motion_max), pr.motion_max);
                if (pr.motion_min > pr.motion_max) std::swap(pr.motion_min, pr.motion_max);
                pr.center = 0.5f * (pr.motion_min + pr.motion_max);
                pr.range = std::max(0.0f, pr.motion_max - pr.motion_min);
            }
            else if (sel == "motionratio") pr.motion_ratio = std::clamp(fin(num(pr.motion_ratio), pr.motion_ratio), 0.01f, 32.0f);
            else if (sel == "speed") pr.speed = std::clamp(fin(num(pr.speed), pr.speed), 0.001f, 100.0f);
            else if (sel == "range") {
                pr.range = std::clamp(fin(num(pr.range), pr.range), 0.0f, 720.0f);
                pr.motion_min = pr.center - 0.5f * pr.range;
                pr.motion_max = pr.center + 0.5f * pr.range;
            }
            else if (sel == "center") {
                pr.center = std::clamp(fin(num(pr.center), pr.center), -360.0f, 360.0f);
                pr.motion_min = pr.center - 0.5f * pr.range;
                pr.motion_max = pr.center + 0.5f * pr.range;
            }
            else if (sel == "phase") pr.phase = std::clamp(fin(num(pr.phase), pr.phase), 0.0f, 1.0f);
            else return false;
        }
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("Sustain");
        b.addInt("Layers", "layers", nlayers, 1, sus::kMaxLayers);
        b.addBool("Circular next allocation", "nextcirc", next_circ);
        b.addFloat("Grain / frozen window (ms)", "grdur", ly[0].grain_ms, 20.0f, 600000.0f);
        b.addCombo("At points pick (seq/rand)", "pick", ly[0].pick_rand ? 1 : 0, {"seq", "rand"});
        b.addInt("Overlapping grains (pairs)", "overlap", ly[0].voices, 2, 16);
        b.addBool("Pitch-synchronous grains", "pitchsync", ly[0].pitchsync);
        b.addFloat("Position jitter (ms)", "jit", ly[0].jit_ms, 0.0f, 60000.0f);
        b.addFloat("Scan (0 frozen, 1 natural)", "scan", ly[0].scan, 0.0f, 4.0f);
        b.addCombo("Grain envelope", "env", ly[0].env, {"hann", "triangle", "tukey", "gauss", "expodec", "rexpodec",
                                                        "sine", "rect", "welch", "blackman"});

        b.section("Buffer");
        b.addText("Buffer (empty = internal)", "buffer", buffer_name.c_str());
        b.addFloat("Internal length (s)", "seconds", seconds, 0.1f, 600.0f);
        b.addInt("Channels (0 = follow buffer)", "channels", channels_arg, 0, sus::kMaxBufCh);
        b.addBool("Loop recording", "looprec", looprec.load());

        b.section("Pitch");
        b.addFloat("Semitones", "pitch", ly[0].pitch_st, -48.0f, 48.0f);
        b.addFloat("Glide (ms)", "glide", ly[0].glide_ms, 0.0f, 5000.0f);

        b.section("Envelope and output");
        b.addFloat("Attack (ms)", "attack", ly[0].attack_ms, 0.0f, 60000.0f);
        b.addFloat("Release (ms)", "rel", ly[0].release_ms, 1.0f, 60000.0f);
        b.addFloat("Hold (ms, 0 = until release)", "hold", ly[0].hold_ms, 0.0f, 600000.0f);
        b.addCombo("Curve", "curve", ly[0].curve, {"linear", "exp", "scurve"});
        b.addBool("Legato (trig swaps material, no new attack)", "legato", ly[0].legato);
        b.addFloat("Stop fade (ms)", "stopfade", ly[0].stopfade_ms, 0.5f, 1000.0f);
        b.addFloat("Retrig fade/delay (ms)", "retrig", ly[0].retrig_ms, 0.0f, 10000.0f);
        b.addFloat("Gain (dB)", "gain", ly[0].gain_db, -60.0f, 24.0f);
        b.addFloat("Wet mix", "mix", ly[0].mix, 0.0f, 1.0f);

        b.section("Analysis");
        b.addFloat("Lowest f0 (Hz)", "minf0", gl.minf0, 30.0f, 400.0f);
        b.addFloat("Highest f0 (Hz)", "maxf0", gl.maxf0, 50.0f, 2000.0f);
        b.addInt("Random seed", "seed", gl.seed, 1, 1000000);
        b.addCombo("Interpolation", "interp", ly[0].interp, {"none", "linear", "cubic"});
        b.addBool("SR compensation (@srcomp)", "srcomp", ly[0].sr_comp);

        if constexpr (kAmb) {
            b.section("Ambisonics");
            b.addInt("Ambisonics order", "ordindex", ord, 0, kMaxOrd);
            b.addCombo("Mode", "mode", mode, {"bus", "encode", "auto", "layers"});
            b.addCombo("Spatial control", "spat", spat_mode, {"internal", "external"});
            b.addText("Scene (empty = none)", "scene", scene_ ? scene_->scene_name.c_str() : initial_scene.c_str());
            b.addBool("Publish particles to scene", "particles", pub_particles);
            b.addFloat("Azimuth (deg)", "az", ly[0].az, -360.0f, 360.0f);
            b.addFloat("Elevation (deg)", "el", ly[0].el, -89.0f, 89.0f);
            b.addFloat("Distance", "dist", ly[0].dist, 0.0f, 100.0f);
            b.addFloat("Spread (0-1)", "spread", ly[0].spread, 0.0f, 1.0f);
            b.addCombo("Motion", "motion", ly[0].motion, {"off", "random", "cw", "ccw", "lissajous"});
            b.addCombo("Motion parameter", "motionparam", ly[0].motion_param, {"azi", "rho", "el"});
            b.addFloat("Motion freq (Hz)", "speed", ly[0].speed, 0.001f, 100.0f);
            b.addFloat("Motion min", "motionmin", ly[0].motion_min, -360.0f, 360.0f);
            b.addFloat("Motion max", "motionmax", ly[0].motion_max, -360.0f, 360.0f);
            b.addFloat("Lissajous ratio", "motionratio", ly[0].motion_ratio, 0.01f, 32.0f);
            b.addFloat("Motion phase (0-1)", "phase", ly[0].phase, 0.0f, 1.0f);
        } else {
            b.section("Output");
            b.addCombo("Mode", "mode", mode, {"mix", "layers"});
        }
        b.section("Appearance");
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

    // ------------------------------------------------------------------ presets
    void savePreset(StateWriter& w) {
        const sus::Params& pr = ly[0];
        w.msg("grdur", {pr.grain_ms});
        w.msg("pick", Atoms().s(pr.pick_rand ? "rand" : "seq"));
        w.msg("overlap", {static_cast<float>(pr.voices)});
        w.msg("pitchsync", {pr.pitchsync ? 1.0f : 0.0f});
        w.msg("jit", {pr.jit_ms});
        w.msg("scan", {pr.scan});
        w.msg("pitch", {pr.pitch_st});
        w.msg("glide", {pr.glide_ms});
        w.msg("attack", {pr.attack_ms});
        w.msg("rel", {pr.release_ms});
        w.msg("hold", {pr.hold_ms});
        w.msg("curve", Atoms().s(sus::curveName(pr.curve)));
        w.msg("legato", {pr.legato ? 1.0f : 0.0f});
        w.msg("nextcirc", {next_circ ? 1.0f : 0.0f});
        w.msg("stopfade", {pr.stopfade_ms});
        w.msg("retrig", {pr.retrig_ms});
        w.msg("gain", {pr.gain_db});
        w.msg("mix", {pr.mix});
        w.msg("env", Atoms().s(gramsci::grain::envName(pr.env)));
        if constexpr (kAmb) {
            const char* mname = mode == 1 ? "encode" : (mode == 2 ? "auto" : (mode == 3 ? "layers" : "bus"));
            w.msg("mode", Atoms().s(mname));
            w.msg("spat", Atoms().s(spat_mode == 1 ? "external" : "internal"));
            w.msg("az", {pr.az});
            w.msg("el", {pr.el});
            w.msg("dist", {pr.dist});
            w.msg("spread", {pr.spread});
            w.msg("motion", Atoms().s(sus::motionName(pr.motion))
                                  .f(pr.speed)
                                  .s(sus::motionParamName(pr.motion_param))
                                  .f(pr.motion_min)
                                  .f(pr.motion_max));
            w.msg("motionratio", {pr.motion_ratio});
            w.msg("phase", {pr.phase});
        } else {
            w.msg("mode", Atoms().s(mode == 1 ? "layers" : "mix"));
        }
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s ? s : "", argc, argv); }
    void presetOutput() { emitState(); }

    // the order decides the channels, the points are the frozen material: both go with the patch. What a
    // `layer <i> ...` message changed in one layer only is data too (panel fields are saved by the keep).
    void saveLayout(StateWriter& w) {
        if (ord != ord_args) w.msg("ord", {static_cast<float>(ord)});
        if (nlayers != 8) w.msg("layers", {static_cast<float>(nlayers)});
        const sus::Params& p0 = ly[0];
        if (p0.npoints > 1 || p0.at_ms[0] > 0.0f) {
            Atoms a;
            for (int i = 0; i < p0.npoints; ++i) a.f(p0.at_ms[i]);
            w.msg("at", a);
        }
        if (p0.pick_rand) w.msg("pick", Atoms().s("rand"));
        for (int i = 1; i < nlayers; ++i) {
            const sus::Params& p = ly[i];
            auto diff = [&](bool cond, const char* sel, const Atoms& a) {
                if (!cond) return;
                Atoms m;
                m.f(static_cast<float>(i));
                m.s(sel);
                for (const auto& x : a.v) m.v.push_back(x);
                w.msg("layer", m);
            };
            bool at_diff = p.npoints != p0.npoints;
            for (int k = 0; k < p.npoints && !at_diff; ++k) at_diff = p.at_ms[k] != p0.at_ms[k];
            Atoms ats;
            for (int k = 0; k < p.npoints; ++k) ats.f(p.at_ms[k]);
            diff(at_diff, "at", ats);
            diff(p.grain_ms != p0.grain_ms, "grdur", Atoms().f(p.grain_ms));
            diff(p.len_ms != p0.len_ms, "len", Atoms().f(p.len_ms));
            diff(p.voices != p0.voices, "overlap", Atoms().f(static_cast<float>(p.voices)));
            diff(p.jit_ms != p0.jit_ms, "jit", Atoms().f(p.jit_ms));
            diff(p.scan != p0.scan, "scan", Atoms().f(p.scan));
            diff(p.pitchsync != p0.pitchsync, "pitchsync", Atoms().f(p.pitchsync ? 1.0f : 0.0f));
            diff(p.env != p0.env, "env", Atoms().s(gramsci::grain::envName(p.env)));
            diff(p.pitch_st != p0.pitch_st, "pitch", Atoms().f(p.pitch_st));
            diff(p.glide_ms != p0.glide_ms, "glide", Atoms().f(p.glide_ms));
            diff(p.attack_ms != p0.attack_ms, "attack", Atoms().f(p.attack_ms));
            diff(p.release_ms != p0.release_ms, "rel", Atoms().f(p.release_ms));
            diff(p.hold_ms != p0.hold_ms, "hold", Atoms().f(p.hold_ms));
            diff(p.curve != p0.curve, "curve", Atoms().s(sus::curveName(p.curve)));
            diff(p.legato != p0.legato, "legato", Atoms().f(p.legato ? 1.0f : 0.0f));
            diff(p.stopfade_ms != p0.stopfade_ms, "stopfade", Atoms().f(p.stopfade_ms));
            diff(p.retrig_ms != p0.retrig_ms, "retrig", Atoms().f(p.retrig_ms));
            diff(p.gain_db != p0.gain_db, "gain", Atoms().f(p.gain_db));
            diff(p.mix != p0.mix, "mix", Atoms().f(p.mix));
            diff(p.mute != p0.mute, "mute", Atoms().f(p.mute ? 1.0f : 0.0f));
            diff(p.solo != p0.solo, "solo", Atoms().f(p.solo ? 1.0f : 0.0f));
            if constexpr (kAmb) {
                diff(p.az != p0.az, "az", Atoms().f(p.az));
                diff(p.el != p0.el, "el", Atoms().f(p.el));
                diff(p.dist != p0.dist, "dist", Atoms().f(p.dist));
                diff(p.spread != p0.spread, "spread", Atoms().f(p.spread));
                diff(p.motion != p0.motion || p.speed != p0.speed || p.motion_param != p0.motion_param ||
                         p.motion_min != p0.motion_min || p.motion_max != p0.motion_max,
                     "motion", Atoms().s(sus::motionName(p.motion))
                                     .f(p.speed)
                                     .s(sus::motionParamName(p.motion_param))
                                     .f(p.motion_min)
                                     .f(p.motion_max));
                diff(p.motion_ratio != p0.motion_ratio, "motionratio", Atoms().f(p.motion_ratio));
                diff(p.phase != p0.phase, "phase", Atoms().f(p.phase));
            }
        }
    }
    bool savesProperty(const std::string& m) const { return kAmb ? m != "ordindex" : true; }

    void setOrder(int o) {
        if (!kAmb) return;
        if (o > kMaxOrd) {
            pd_error(&hdr.pd, "[%s] at most order %d", kName, kMaxOrd);
            o = kMaxOrd;
        }
        if (o == ord) return;
        ord = o;
        nch = amb::channelsForOrder(ord);
        if (hdr.canvas) canvas_update_dsp();
        repaint(gramsci::LAYER_ALL);
    }

    std::string badgeText() const { return ob::text(ord, false, 0, nch); }
    ob::Colors badgeColors() const { return {c_header, c_bg, c_border, c_text, c_accent, c_warn}; }
    bool expanded = true;
    int expanded_h = 0;

    void setExpanded(bool exp) {
        if (expanded == exp) return;
        if (!exp) expanded_h = std::max(this->height(), kAmb ? 48 : 44);
        expanded = exp;
        if (!exp) menu = {};
        this->setSize(this->width(), exp ? std::max(expanded_h, kAmb ? 48 : 44) : static_cast<int>(kHeaderH));
        this->repaint(gramsci::LAYER_ALL);
    }

    ob::Box badgeAt(float W) const { return ob::badgeBox(*this, W - 22.0f, kHeaderH, badgeText()); }

    void openMenu(bool open) {
        menu.open = open;
        menu.hover = ob::kNone;
        repaint(gramsci::LAYER_ALL);
    }
    void pressMenu(float x, float y) {
        if (!kAmb) return;
        const int code = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), kHeaderH, false, x, y);
        openMenu(false);
        if (code == ob::kNone) return;
        if (code >= 0) setOrder(code);
    }
    void mouseMoved(float x, float y, int) {
        if (!menu.open) return;
        const int c = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), kHeaderH, false, x, y);
        if (c != menu.hover) {
            menu.hover = c;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // ------------------------------------------------------------------ output
    int ctrlOutlet() const { return hdr.sigoutlets; }

    void emitList(const char* sel, const std::vector<float>& v) {
        std::vector<t_atom> a(v.size());
        for (size_t i = 0; i < v.size(); ++i) SETFLOAT(&a[i], v[i]);
        this->outletAnything(ctrlOutlet(), gensym(sel), static_cast<int>(a.size()), a.data());
    }

    void emitSym(const char* sel, const char* sym) {
        t_atom a;
        SETSYMBOL(&a, gensym(sym));
        this->outletAnything(ctrlOutlet(), gensym(sel), 1, &a);
    }

    void emitLayerState(int i) {
        const sus::Capture* cap = active[i];
        Atoms a;
        a.f(static_cast<float>(i));
        a.s("state");
        a.f(static_cast<float>(eng[i].state()));
        a.s("f0");
        a.f(cap ? cap->f0 : 0.0f);
        a.s("pos");
        a.f(cap && cap->sr > 0.0f ? 1000.0f * eng[i].position() / cap->sr : 0.0f);
        a.s("grains");
        a.f(static_cast<float>(eng[i].activeGrains()));
        this->outletAnything(ctrlOutlet(), gensym("layer"), static_cast<int>(a.v.size()), a.v.data());
    }

    void emitState() {
        gramsci::grain::BufferView bv;
        const bool have = sourceView(bv);
        emitList("state", {static_cast<float>(eng[0].state())});
        if (nlayers > 1)
            for (int i = 0; i < nlayers; ++i) emitLayerState(i);
        emitList("f0", {active[0] ? active[0]->f0 : 0.0f});
        emitList("grdur", {ly[0].grain_ms});
        emitList("grain", {ly[0].grain_ms});
        emitList("jit", {ly[0].jit_ms});
        emitList("attack", {ly[0].attack_ms});
        emitList("rel", {ly[0].release_ms});
        emitList("pos", {active[0] && active[0]->sr > 0.0f ? 1000.0f * eng[0].position() / active[0]->sr : 0.0f});
        emitList("grains", {static_cast<float>(eng[0].activeGrains())});
        emitList("channels", {static_cast<float>(nch)});
        emitList("points", {active[0] ? static_cast<float>(active[0]->points) : 0.0f});
        emitList("sr", {static_cast<float>(sr)});
        emitList("hop", {static_cast<float>(eng[0].lastHop())});
        emitList("grainlen", {static_cast<float>(eng[0].lastGrain())});
        emitList("layers", {static_cast<float>(nlayers)});
        if (have) {
            const float bsr = bv.sr > 0.0f ? bv.sr : static_cast<float>(sr);
            emitList("write", {1000.0f * static_cast<float>(std::max<long>(0, writeHead(bv))) / bsr});
            emitList("valid", {validMs(bv)});
        }
        emitList("recording", {recording.load() ? 1.0f : 0.0f});
        if constexpr (kAmb) {
            emitList("ord", {static_cast<float>(ord)});
            emitSym("mode", mode == 1 ? "encode" : (mode == 2 ? "auto" : (mode == 3 ? "layers" : "bus")));
            emitSym("spat", spat_mode == 1 ? "external" : "internal");
            emitList("spread", {ly[0].spread});
            emitList("az", {ly[0].az});
        } else {
            emitSym("mode", mode == 1 ? "layers" : "mix");
        }
    }

    void setupScene() {
        if constexpr (!kAmb) return;
        scene_ = std::make_unique<gramsci::scene::Client>();
        gramsci::scene::Callbacks cb;
        cb.onSrcFull = [this](const std::vector<gramsci::spk::Source>& list) {
            if (spat_mode != 1) return;
            const int n = std::min(nlayers, static_cast<int>(list.size()));
            for (int i = 0; i < n; ++i) {
                ly[i].az = list[static_cast<size_t>(i)].az;
                ly[i].el = std::clamp(list[static_cast<size_t>(i)].el, -89.0f, 89.0f);
                ly[i].dist = std::clamp(list[static_cast<size_t>(i)].r, 0.0f, 100.0f);
                ly[i].spread = std::clamp(list[static_cast<size_t>(i)].spread, 0.0f, 1.0f);
            }
            repaint(gramsci::LAYER_MAIN);
        };
        cb.onSrcOne = [this](int idx, float az, float el, float r, float spread, bool, float, const std::string&) {
            if (spat_mode != 1 || idx < 0 || idx >= nlayers) return;
            ly[idx].az = az;
            ly[idx].el = std::clamp(el, -89.0f, 89.0f);
            ly[idx].dist = std::clamp(r, 0.0f, 100.0f);
            ly[idx].spread = std::clamp(spread, 0.0f, 1.0f);
            repaint(gramsci::LAYER_MAIN);
        };
        scene_->init(gramsci::scene::Role::Enc, std::move(cb));
        if (!initial_scene.empty()) scene_->setScene(initial_scene, hdr.canvas, true);
    }

    void syncScene() {
        if constexpr (!kAmb) return;
        if (!scene_ || !scene_->joined()) return;
        if (spat_mode == 0) {
            if (sc_full_dirty) {
                std::vector<gramsci::spk::Source> list(static_cast<size_t>(nlayers));
                for (int i = 0; i < nlayers; ++i) {
                    const bool act = eng[i].state() != sus::Engine::kIdle;
                    const float az = (act && ly[i].motion != sus::kMotionOff) ? eng[i].az() : ly[i].az;
                    const float el = (act && ly[i].motion != sus::kMotionOff) ? eng[i].el() : ly[i].el;
                    const float dist = (act && ly[i].motion != sus::kMotionOff) ? eng[i].dist() : ly[i].dist;
                    auto& s = list[static_cast<size_t>(i)];
                    s.az = az;
                    s.el = el;
                    s.r = dist;
                    s.spread = ly[i].spread;
                    s.active = act;
                    s.name = "L" + std::to_string(i);
                    sc_cache[i] = {az, el, dist, ly[i].spread, act, true};
                }
                scene_->publishSources(list);
                sc_full_dirty = false;
            } else {
                for (int i = 0; i < nlayers; ++i) {
                    const bool act = eng[i].state() != sus::Engine::kIdle;
                    const float az = (act && ly[i].motion != sus::kMotionOff) ? eng[i].az() : ly[i].az;
                    const float el = (act && ly[i].motion != sus::kMotionOff) ? eng[i].el() : ly[i].el;
                    const float d = (act && ly[i].motion != sus::kMotionOff) ? eng[i].dist() : ly[i].dist;
                    const float sp = ly[i].spread;
                    const SceneCache& c = sc_cache[i];
                    if (!c.init || std::fabs(az - c.az) > 0.05f || std::fabs(el - c.el) > 0.05f ||
                        std::fabs(d - c.dist) > 0.002f || std::fabs(sp - c.spread) > 0.002f || act != c.active) {
                        scene_->publishSourceOne(i, az, el, d, sp, act);
                        sc_cache[i] = {az, el, d, sp, act, true};
                    }
                }
            }
        }
        if (pub_particles) {
            std::vector<gramsci::scene::Particle> pts;
            pts.reserve(gramsci::scene::kMaxParticles);
            sus::Engine::GrainViz buf[sus::Engine::kMaxLayerViz];
            for (int i = 0; i < nlayers && static_cast<int>(pts.size()) < gramsci::scene::kMaxParticles; ++i) {
                const int n = eng[i].copyParticles(buf, sus::Engine::kMaxLayerViz);
                for (int k = 0; k < n && static_cast<int>(pts.size()) < gramsci::scene::kMaxParticles; ++k) {
                    const float env = std::sin(3.14159265f * std::clamp(buf[k].ph, 0.0f, 1.0f));
                    gramsci::scene::Particle pt{buf[k].azi, buf[k].el, buf[k].rho,
                                                std::clamp(0.15f + 0.85f * env, 0.0f, 1.0f)};
                    pt.db = buf[k].db;
                    pt.st = buf[k].st;
                    pt.dur = buf[k].dur;
                    pt.pos = buf[k].pos;
                    pt.src = i;
                    pts.push_back(pt);
                }
            }
            if (!pts.empty() || last_pub_particles > 0) {
                scene_->publishParticles(pts);
                last_pub_particles = pts.size();
            }
        }
    }

    static void onGuiTick(GrSustain* self) {
        bool dirty = false;
        {
            gramsci::StateLock lk(self->stateMutex());
            const float pk = self->peak.exchange(0.0f, std::memory_order_relaxed);
            const float fall = self->shown_peak * 0.8f;
            const float next = std::max(pk, fall < 1e-4f ? 0.0f : fall);
            if (std::fabs(next - self->shown_peak) > 0.004f) {
                self->shown_peak = next;
                dirty = true;
            }
            const int have = self->internal() ? static_cast<int>(self->int_ga.size()) : self->src.channels();
            if (have != self->shown_channels) {
                self->shown_channels = have;
                dirty = true;
            }
            const int act_gr = self->totalActiveGrains();
            if (act_gr != self->shown_grains) {
                self->shown_grains = act_gr;
                dirty = true;
            }
            for (int i = 0; i < self->nlayers; ++i) {
                const int st = self->eng[i].state();
                if (st != sus::Engine::kIdle && self->ly[i].motion != sus::kMotionOff && self->spat_mode == 0)
                    dirty = true;
                if (st == self->shown_states[i]) continue;
                self->shown_states[i] = st;
                if (self->nlayers > 1) self->emitLayerState(i);
                if (i == 0) self->emitList("state", {static_cast<float>(st)});
                dirty = true;
            }
        }
        if (dirty && self->expanded) self->repaint(gramsci::LAYER_MAIN);
        clock_delay(self->gui_clock, 50.0);
    }

    static void onSceneTick(GrSustain* self) {
        if constexpr (kAmb) self->syncScene();
        clock_delay(self->scene_clock, 25.0);
    }

    static void onPollTick(GrSustain* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->internal()) self->src.poll(self);
        clock_delay(self->poll_clock, 400.0);
    }

    static void onFreeTick(GrSustain* self) {
        for (auto& r : self->retired) delete r.exchange(nullptr);
        clock_delay(self->free_clock, 2000.0);
    }

    // ------------------------------------------------------------------ drawing
    const char* stateName() const {
        switch (eng[0].state()) {
            case 1: return "sustain";
            case 2: return "release";
            default: return "idle";
        }
    }

    std::string sourceLabel() {
        if (internal()) {
            char b[48];
            std::snprintf(b, sizeof b, "internal %.1fs %dch", static_cast<double>(seconds), internalChannels());
            return b;
        }
        const int have = src.channels();
        if (have <= 0) return buffer_name + ": not found";
        return buffer_name + " " + std::to_string(have) + "ch";
    }

    gramsci::Color layerColor(int i) const {
        if (i <= 0) return c_graph;
        const float h = c_graph.h + 0.1459f * static_cast<float>(i);
        return gramsci::Color::fromHSB(h - std::floor(h), std::clamp(c_graph.s, 0.35f, 0.8f),
                                       std::clamp(c_graph.v, 0.55f, 0.95f));
    }

    // small squares, one per layer (layer colors), plus a recording dot (compact mode)
    float drawLayerDots(gramsci::Graphics& g, float right, float cy) {
        const bool rec = recording.load();
        if (nlayers <= 1 && !rec) return 0.0f;
        const float sz = 6.0f, gap = 2.5f;
        const int count = (nlayers > 1 ? nlayers : 0) + (rec ? 1 : 0);
        float x = right - static_cast<float>(count) * (sz + gap);
        for (int i = 0; i < nlayers && nlayers > 1; ++i) {
            const int st = eng[i].state();
            const gramsci::Color lc = layerColor(i);
            gramsci::Color c = st == 1 ? lc : (st == 2 ? c_warn : lc.withAlpha(0.22f));
            if (ly[i].mute) c = c_dim;
            g.setColor(c);
            g.fillRoundedRect(x, cy - sz * 0.5f, sz, sz, 1.5f);
            x += sz + gap;
        }
        if (rec) {
            g.setColor(c_clip);
            g.fillRoundedRect(x, cy - sz * 0.5f, sz, sz, 3.0f);
        }
        return static_cast<float>(count) * (sz + gap);
    }

    ob::Box spatBox(float W) const {
        const ob::Box bb = badgeAt(W);
        const float sw = 48.0f;
        return {bb.x - sw - 4.0f, 3.0f, sw, kHeaderH - 6.0f};
    }

    static void globalCtrlSlot(int slot, float W, float y_ctrl, float& x, float& y, float& w, float& h) {
        if constexpr (kAmb) {
            // 0: next, 1: relnewest, 2: reloldest, 3: release all, 4: az, 5: el, 6: rho, 7: atk, 8: jit, 9: rel, 10: gr
            static constexpr float weights[11] = {0.48f, 0.48f, 0.48f, 0.48f, 0.96f, 0.90f, 0.90f, 1.08f, 1.06f, 1.08f, 1.08f};
            constexpr float total_w = 8.98f;
            const float gap = 2.5f;
            const float usable = std::max(80.0f, W - 16.0f - 10.0f * gap);
            float ox = 8.0f;
            for (int s = 0; s < slot; ++s) ox += usable * (weights[s] / total_w) + gap;
            x = ox;
            y = y_ctrl;
            w = std::max(13.0f, usable * (weights[slot] / total_w));
            h = 18.0f;
        } else {
            // 0: next, 1: relnewest, 2: reloldest, 3: release all, 4: atk, 5: jit, 6: rel, 7: gr
            static constexpr float weights[8] = {0.52f, 0.52f, 0.52f, 0.52f, 1.12f, 1.10f, 1.12f, 1.12f};
            constexpr float total_w = 6.54f;
            const float gap = 3.0f;
            const float usable = std::max(80.0f, W - 16.0f - 7.0f * gap);
            float ox = 8.0f;
            for (int s = 0; s < slot; ++s) ox += usable * (weights[s] / total_w) + gap;
            x = ox;
            y = y_ctrl;
            w = std::max(13.0f, usable * (weights[slot] / total_w));
            h = 18.0f;
        }
    }

    static void layerCellRect(int col, float row_y, float row_h, float W, float& x, float& y, float& w, float& h) {
        constexpr int ncols = kAmb ? 8 : 5;
        const float led_w = 28.0f;
        const float gap = 2.0f;
        const float x0 = 8.0f + led_w + 3.0f;
        const float usable = std::max(40.0f, W - 8.0f - x0);
        const float cw = (usable - static_cast<float>(ncols - 1) * gap) / static_cast<float>(ncols);
        x = x0 + static_cast<float>(col) * (cw + gap);
        y = row_y + 1.0f;
        w = std::max(10.0f, cw);
        h = std::max(10.0f, row_h - 2.0f);
    }

    static std::string fmtMs(float ms) {
        char b[24];
        if (ms >= 1000.0f) std::snprintf(b, sizeof b, "%.1fs", static_cast<double>(ms * 0.001f));
        else std::snprintf(b, sizeof b, "%.0fms", static_cast<double>(ms));
        return b;
    }

    static std::string fmtMsShort(float ms) {
        char b[24];
        if (ms >= 1000.0f) std::snprintf(b, sizeof b, "%.1fs", static_cast<double>(ms * 0.001f));
        else std::snprintf(b, sizeof b, "%.0f", static_cast<double>(ms));
        return b;
    }

    static std::string fmtPitch(float st) {
        if (std::fabs(st) < 0.005f) return "0";
        char b[24];
        std::snprintf(b, sizeof b, "%+.2f", static_cast<double>(st));
        std::string s = b;
        if (s.find('.') != std::string::npos) {
            while (!s.empty() && s.back() == '0') s.pop_back();
            if (!s.empty() && s.back() == '.') s.pop_back();
        }
        return s;
    }

    static std::string fmtEditNum(float v) {
        char b[32];
        std::snprintf(b, sizeof b, "%.3f", static_cast<double>(v));
        std::string s = b;
        if (s.find('.') != std::string::npos) {
            while (!s.empty() && s.back() == '0') s.pop_back();
            if (!s.empty() && s.back() == '.') s.pop_back();
        }
        return s;
    }

    void layerTableMetrics(float W, float H, float y_ctrl, float& y_hdr, float& y_rows, float& avail_h, float& row_h,
                           int& vis_layers, int& max_scroll, float& table_w) {
        y_hdr = y_ctrl + 21.0f;
        y_rows = y_hdr + 13.0f;
        avail_h = std::max(14.0f, H - 8.0f - y_rows);
        row_h = std::clamp(avail_h / static_cast<float>(std::max(1, nlayers)), 14.0f, 20.0f);
        vis_layers = std::max(1, std::min(nlayers, static_cast<int>(avail_h / row_h)));
        max_scroll = std::max(0, nlayers - vis_layers);
        scroll_row_ = std::clamp(scroll_row_, 0, max_scroll);
        table_w = max_scroll > 0 ? std::max(80.0f, W - 10.0f) : W;
    }

    float cellDefault(int m) const {
        switch (m) {
            case DragGlobalAtk:
            case DragLayerAtk: return 20.0f;
            case DragGlobalRel:
            case DragLayerRel: return 50.0f;
            case DragGlobalJit:
            case DragLayerJit: return 10.0f;
            case DragGlobalGr:
            case DragLayerGr: return 100.0f;
            case DragGlobalRho:
            case DragLayerRho: return 1.0f;
            default: return 0.0f;
        }
    }

    float cellClamp(int m, float v) const {
        switch (m) {
            case DragGlobalAtk:
            case DragLayerAtk:
            case DragGlobalJit:
            case DragLayerJit: return std::clamp(v, 0.0f, 60000.0f);
            case DragGlobalRel:
            case DragLayerRel: return std::clamp(v, 1.0f, 60000.0f);
            case DragGlobalGr:
            case DragLayerGr: return std::clamp(v, 20.0f, 600000.0f);
            case DragGlobalAz:
            case DragLayerAz: return std::clamp(v, -180.0f, 180.0f);
            case DragGlobalEl:
            case DragLayerEl: return std::clamp(v, -89.0f, 89.0f);
            case DragGlobalRho:
            case DragLayerRho: return std::clamp(v, 0.0f, 100.0f);
            case DragLayerPitch: return std::clamp(v, -48.0f, 48.0f);
            default: return v;
        }
    }

    float cellValue(int m, int layer) const {
        const int i = std::clamp(layer, 0, sus::kMaxLayers - 1);
        switch (m) {
            case DragGlobalAtk: return ly[0].attack_ms;
            case DragGlobalJit: return ly[0].jit_ms;
            case DragGlobalRel: return ly[0].release_ms;
            case DragGlobalGr: return ly[0].grain_ms;
            case DragGlobalAz: return ly[0].az;
            case DragGlobalEl: return ly[0].el;
            case DragGlobalRho: return ly[0].dist;
            case DragLayerAtk: return ly[i].attack_ms;
            case DragLayerRel: return ly[i].release_ms;
            case DragLayerAz: return ly[i].az;
            case DragLayerEl: return ly[i].el;
            case DragLayerRho: return ly[i].dist;
            case DragLayerGr: return ly[i].grain_ms;
            case DragLayerJit: return ly[i].jit_ms;
            case DragLayerPitch: return ly[i].pitch_st;
            default: return 0.0f;
        }
    }

    void applyCellValue(int m, int layer, float v) {
        const float val = cellClamp(m, v);
        switch (m) {
            case DragGlobalAtk: setParam("attack", 1, &floatAtom(val)); break;
            case DragGlobalJit: setParam("jit", 1, &floatAtom(val)); break;
            case DragGlobalRel: setParam("rel", 1, &floatAtom(val)); break;
            case DragGlobalGr: setParam("grdur", 1, &floatAtom(val)); break;
            case DragGlobalAz:
                setParam("az", 1, &floatAtom(val));
                if constexpr (kAmb) syncScene();
                break;
            case DragGlobalEl:
                setParam("el", 1, &floatAtom(val));
                if constexpr (kAmb) syncScene();
                break;
            case DragGlobalRho:
                setParam("dist", 1, &floatAtom(val));
                if constexpr (kAmb) syncScene();
                break;
            case DragLayerAtk: setParamLayer(layer, "attack", 1, &floatAtom(val)); break;
            case DragLayerRel: setParamLayer(layer, "rel", 1, &floatAtom(val)); break;
            case DragLayerAz:
                setParamLayer(layer, "az", 1, &floatAtom(val));
                if constexpr (kAmb) syncScene();
                break;
            case DragLayerEl:
                setParamLayer(layer, "el", 1, &floatAtom(val));
                if constexpr (kAmb) syncScene();
                break;
            case DragLayerRho:
                setParamLayer(layer, "dist", 1, &floatAtom(val));
                if constexpr (kAmb) syncScene();
                break;
            case DragLayerGr: setParamLayer(layer, "grdur", 1, &floatAtom(val)); break;
            case DragLayerJit: setParamLayer(layer, "jit", 1, &floatAtom(val)); break;
            case DragLayerPitch: setParamLayer(layer, "pitch", 1, &floatAtom(val)); break;
            default: break;
        }
        this->repaint(gramsci::LAYER_MAIN);
    }

    bool isEditing(int m, int layer = -1) const {
        return typing_ && edit_mode_ == m && (layer < 0 || edit_layer_ == layer);
    }

    std::string typingDisplay() const { return edit_buf_.empty() ? "_" : edit_buf_; }

    void startKeyCapture() {
        if (keymon_on_ || !this->needsKeyCapture()) return;
        keymon_on_ = true;
        gr_keymon::start();
        if (key_clock_) clock_delay(key_clock_, 15.0);
    }

    void stopKeyCapture() {
        if (!keymon_on_) return;
        keymon_on_ = false;
        gr_keymon::stop();
        if (key_clock_) clock_unset(key_clock_);
    }

    static void onKeyPoll(GrSustain* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->keymon_on_) return;
        int code;
        while (self->keymon_on_ && gr_keymon::pop(code)) self->keyCode(code);
        if (self->keymon_on_ && self->key_clock_) clock_delay(self->key_clock_, 15.0);
    }

    void startTyping(int m, int layer) {
        if (typing_) confirmTyping();
        typing_ = true;
        edit_mode_ = m;
        edit_layer_ = layer;
        edit_buf_ = fmtEditNum(cellValue(m, layer));
        replace_on_type_ = true;
        startKeyCapture();
        this->repaint(gramsci::LAYER_MAIN);
    }

    void confirmTyping() {
        if (!typing_) return;
        typing_ = false;
        stopKeyCapture();
        char* end = nullptr;
        const double v = std::strtod(edit_buf_.c_str(), &end);
        if (end != edit_buf_.c_str() && !edit_buf_.empty())
            applyCellValue(edit_mode_, edit_layer_, static_cast<float>(v));
        else
            this->repaint(gramsci::LAYER_MAIN);
        edit_mode_ = DragNone;
    }

    void cancelTyping() {
        if (!typing_) return;
        typing_ = false;
        edit_mode_ = DragNone;
        stopKeyCapture();
        this->repaint(gramsci::LAYER_MAIN);
    }

    void typeChar(char c) {
        if (replace_on_type_) { edit_buf_.clear(); replace_on_type_ = false; }
        edit_buf_ += c;
        this->repaint(gramsci::LAYER_MAIN);
    }

    void backspace() {
        if (replace_on_type_) { edit_buf_.clear(); replace_on_type_ = false; }
        else if (!edit_buf_.empty()) edit_buf_.pop_back();
        this->repaint(gramsci::LAYER_MAIN);
    }

    bool keyCode(int code) {
        if (!typing_) return false;
        if (code == 13 || code == 10) { confirmTyping(); return true; }
        if (code == 27) { cancelTyping(); return true; }
        if (code == 8 || code == 127) { backspace(); return true; }
        if (code >= 32 && code <= 126) {
            const char c = static_cast<char>(code);
            if (c != '\0' && std::strchr("0123456789.+-eE", c)) { typeChar(c); return true; }
        }
        return false;
    }

    void keyName(const std::string& n) {
        if (!typing_) return;
        if (n == "Return" || n == "Enter") confirmTyping();
        else if (n == "Escape") cancelTyping();
        else if (n == "BackSpace") backspace();
        else if (n.size() == 1 && std::strchr("0123456789+-", n[0])) typeChar(n[0]);
        else if (n == "period" || n == ".") typeChar('.');
        else if (n == "minus" || n == "-") typeChar('-');
        else if (n == "plus" || n == "+") typeChar('+');
        else if (n.size() == 4 && n.rfind("KP_", 0) == 0 && std::isdigit(static_cast<unsigned char>(n[3]))) typeChar(n[3]);
        else if (n == "e" || n == "E") typeChar(shift_key_ ? 'E' : 'e');
    }

    bool duplicateKey(int route, int code) {
        const double now = clock_getlogicaltime();
        if (echo_route_ && echo_route_ != route && echo_code_ == code && echo_time_ == now) {
            echo_route_ = 0;
            return true;
        }
        echo_route_ = route;
        echo_code_ = code;
        echo_time_ = now;
        echo_used_ = false;
        return false;
    }

    static int nameCode(const std::string& n) {
        if (n == "Return" || n == "Enter") return 10;
        if (n == "Escape") return 27;
        if (n == "BackSpace") return 8;
        if (n == "period") return '.';
        if (n == "minus") return '-';
        if (n == "plus") return '+';
        if (n.size() == 1) return static_cast<unsigned char>(n[0]);
        if (n.size() == 4 && n.rfind("KP_", 0) == 0) return static_cast<unsigned char>(n[3]);
        return 0;
    }

    void onInlet(int idx, t_symbol*, int argc, t_atom* argv) {
        auto atomText = [](const t_atom& a) -> std::string {
            if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
            char b[48];
            std::snprintf(b, sizeof b, "%g", static_cast<double>(a.a_w.w_float));
            return b;
        };
        if (idx == KEY) {
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                const int code = static_cast<int>(atom_getfloat(&argv[0]));
                if (duplicateKey(HASH, code)) key_consumed_ = echo_used_;
                else key_consumed_ = echo_used_ = typing_ && keyCode(code);
            }
        } else if (idx == KEYNAME || idx == LUAKEYS) {
            if (argc < 2 || argv[0].a_type != A_FLOAT) return;
            const bool down = atom_getfloat(&argv[0]) != 0.0f;
            const std::string name = atomText(argv[1]);
            if (name == "Shift_L" || name == "Shift_R") { shift_key_ = down; return; }
            if (!down) return;
            if (key_consumed_) { key_consumed_ = false; return; }
            const int code = nameCode(name);
            if (code == 0 || !duplicateKey(HASH, code)) { keyName(name); echo_used_ = true; }
        }
    }

    void drawCtrlIconBox(gramsci::Graphics& g, float x, float y, float w, float h, int kind,
                         bool active_tint, gramsci::Color tint) {
        g.setColor(active_tint ? tint.withAlpha(0.20f) : c_header.withAlpha(0.65f));
        g.fillRoundedRect(x, y, w, h, 3.5f);
        g.setColor(active_tint ? tint : c_border);
        g.strokeRoundedRect(x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, 3.5f, 1.0f);
        const float cx = x + w * 0.5f, cy = y + h * 0.5f;
        const gramsci::Color fg = active_tint ? tint : c_text;
        g.setColor(fg);
        auto drawX = [&](float x0, float y0, float r) {
            g.drawLine(x0 - r, y0 - r, x0 + r, y0 + r, 1.3f);
            g.drawLine(x0 - r, y0 + r, x0 + r, y0 - r, 1.3f);
        };
        if (kind == 0) {
            // next: play triangle + plus
            gramsci::Path p(cx - 5.0f, cy - 3.4f);
            p.lineTo(cx + 0.2f, cy);
            p.lineTo(cx - 5.0f, cy + 3.4f);
            p.close();
            g.fillPath(p);
            g.drawLine(cx + 1.5f, cy, cx + 5.1f, cy, 1.3f);
            g.drawLine(cx + 3.3f, cy - 1.8f, cx + 3.3f, cy + 1.8f, 1.3f);
        } else if (kind == 1 || kind == 2) {
            // 1 = relnewest (x on top bar), 2 = reloldest (x on bottom bar)
            const float xL = cx - 5.0f, xR = cx + 0.5f;
            const float ys[3] = {cy - 3.4f, cy, cy + 3.4f};
            const int target = (kind == 1) ? 0 : 2;
            for (int k = 0; k < 3; ++k) {
                g.setColor(k == target ? fg : fg.withAlpha(0.75f));
                g.drawLine(xL, ys[k], k == target ? xR - 0.5f : xR + 4.5f, ys[k], 1.3f);
            }
            g.setColor(fg);
            drawX(cx + 3.2f, ys[target], 1.8f);
        } else {
            // 3 = release all: 3 bars + x
            const float xL = cx - 5.2f, xR = cx + 0.2f;
            for (int k = -1; k <= 1; ++k)
                g.drawLine(xL, cy + static_cast<float>(k) * 3.2f, xR, cy + static_cast<float>(k) * 3.2f, 1.3f);
            drawX(cx + 3.4f, cy, 2.2f);
        }
    }

    void drawCtrlBox(gramsci::Graphics& g, float x, float y, float w, float h, const std::string& label,
                     bool active_tint, gramsci::Color tint, float fsz = 8.0f) {
        g.setColor(active_tint ? tint.withAlpha(0.20f) : c_header.withAlpha(0.65f));
        g.fillRoundedRect(x, y, w, h, 3.5f);
        g.setColor(active_tint ? tint : c_border);
        g.strokeRoundedRect(x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, 3.5f, 1.0f);
        g.setColor(active_tint ? tint : c_text);
        this->drawTextCY(g, label, x + 3.0f, y + h * 0.5f, std::max(4.0f, w - 6.0f), fsz);
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        const float fs = 9.0f;
        char buf[64];
        const float top = kAmb ? kHeaderH : ((!expanded || H >= 80.0f) ? kHeaderH : 0.0f);
        const bool has_ctrl = expanded && H >= top + 28.0f;
        const bool has_layers = expanded && H >= top + 64.0f;
        const int act_gr = totalActiveGrains();

        if constexpr (kAmb) {
            const float cy_h = kHeaderH * 0.5f;
            g.setColor(c_header);
            g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, kHeaderH - (expanded ? 0.0f : 2.0f), 5.0f);
            if (expanded) {
                g.setColor(c_border.withAlpha(0.5f));
                g.drawLine(1.0f, kHeaderH, W - 1.0f, kHeaderH, 1.0f);
            }
            const float nx = this->drawObjectName(g, kName, 8.0f, cy_h, 8.5f, c_text, c_header);
            float hx = 8.0f + nx + 6.0f;
            if (mode != 1) {
                const char* mtxt = mode == 0 ? "bus" : (mode == 2 ? "auto" : "layers");
                g.setColor(c_accent);
                this->drawTextCY(g, mtxt, hx, cy_h, 44.0f, 8.0f);
                hx += 40.0f;
            }
            const ob::Box sb = spatBox(W);
            const ob::Box bb = badgeAt(W);
            ob::drawBadge(*this, g, bb, badgeText(), false, menu.open, badgeColors());
            drawCtrlBox(g, sb.x, sb.y, sb.w, sb.h, spat_mode == 1 ? "spat:ext" : "spat:int",
                        spat_mode == 1, c_accent, 7.5f);
            const float info_w = sb.x - hx - 6.0f;
            if (info_w > 36.0f) {
                std::snprintf(buf, sizeof buf, "%dgr  %s", act_gr, sourceLabel().c_str());
                const int have = internal() ? static_cast<int>(int_ga.size()) : src.channels();
                g.setColor(!internal() && (have <= 0 || have < nch) ? c_warn : c_dim);
                this->drawTextCY(g, buf, hx, cy_h, info_w, 8.0f);
            }
            g.setColor(c_text.withAlpha(0.75f));
            const float cd = expanded ? 1.8f : -1.8f;
            g.drawLine(W - 14.0f, cy_h + cd, W - 11.0f, cy_h - cd, 1.4f);
            g.drawLine(W - 11.0f, cy_h - cd, W - 8.0f, cy_h + cd, 1.4f);
        } else if (top > 0.0f) {
            const float cy_h = top * 0.5f;
            g.setColor(c_header);
            g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, top - (expanded ? 0.0f : 2.0f), 5.0f);
            if (expanded) {
                g.setColor(c_border.withAlpha(0.5f));
                g.drawLine(1.0f, top, W - 1.0f, top, 1.0f);
            }
            const float nx = this->drawObjectName(g, kName, 8.0f, cy_h, 8.5f, c_text, c_header);
            float hx = 8.0f + nx + 6.0f;
            if (mode == 1) {
                g.setColor(c_accent);
                this->drawTextCY(g, "layers", hx, cy_h, 40.0f, 8.0f);
                hx += 38.0f;
            }
            const float dots_w = recording.load() ? 10.0f : 0.0f;
            std::snprintf(buf, sizeof buf, "%dgr  %s", act_gr, sourceLabel().c_str());
            g.setColor(c_dim);
            this->drawTextCY(g, buf, hx, cy_h, std::max(10.0f, W - hx - 24.0f - dots_w), 8.0f);
            if (recording.load()) {
                g.setColor(c_clip);
                g.fillRoundedRect(W - 30.0f, cy_h - 3.0f, 6.0f, 6.0f, 3.0f);
            }
            g.setColor(c_text.withAlpha(0.75f));
            const float cd = expanded ? 1.8f : -1.8f;
            g.drawLine(W - 14.0f, cy_h + cd, W - 11.0f, cy_h - cd, 1.4f);
            g.drawLine(W - 11.0f, cy_h - cd, W - 8.0f, cy_h + cd, 1.4f);
        }
        if (!expanded) {
            g.setColor(c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
            return;
        }
        if (top <= 0.0f) {
            const float cy = has_ctrl ? (H - 28.0f) * 0.5f : H * 0.5f;
            this->drawObjectName(g, kName, 8.0f, cy, 9.0f, c_text, c_bg);
            g.setColor(eng[0].state() == 0 ? c_dim : c_accent);
            this->drawTextCY(g, stateName(), 82.0f, cy, 48.0f, fs);
            std::snprintf(buf, sizeof buf, "%d gr", act_gr);
            g.setColor(act_gr > 0 ? c_accent : c_dim);
            this->drawTextCY(g, buf, 134.0f, cy, 44.0f, fs);
            drawLayerDots(g, W - 8.0f, cy + 1.0f);
        }

        const float y_ctrl = has_layers ? (top + 3.0f) : (H - 26.0f);
        if (has_ctrl) {
            bool any_play = false, any_rel = false;
            for (int i = 0; i < nlayers; ++i) {
                any_play = any_play || eng[i].state() == sus::Engine::kPlaying;
                any_rel = any_rel || eng[i].state() == sus::Engine::kReleasing;
            }
            float sx, sy, sw, sh;
            globalCtrlSlot(0, W, y_ctrl, sx, sy, sw, sh);
            drawCtrlIconBox(g, sx, sy, sw, sh, 0, any_play, c_accent);
            globalCtrlSlot(1, W, y_ctrl, sx, sy, sw, sh);
            drawCtrlIconBox(g, sx, sy, sw, sh, 1, any_rel, c_warn);
            globalCtrlSlot(2, W, y_ctrl, sx, sy, sw, sh);
            drawCtrlIconBox(g, sx, sy, sw, sh, 2, any_rel, c_warn);
            globalCtrlSlot(3, W, y_ctrl, sx, sy, sw, sh);
            drawCtrlIconBox(g, sx, sy, sw, sh, 3, any_rel, c_warn);
            int s = 4;
            if constexpr (kAmb) {
                char ab[24];
                globalCtrlSlot(s++, W, y_ctrl, sx, sy, sw, sh);
                std::snprintf(ab, sizeof ab, "az %.0f", static_cast<double>(ly[0].az));
                drawCtrlBox(g, sx, sy, sw, sh, isEditing(DragGlobalAz) ? typingDisplay() : ab,
                            drag_mode_ == DragGlobalAz || isEditing(DragGlobalAz), c_accent, 7.5f);
                globalCtrlSlot(s++, W, y_ctrl, sx, sy, sw, sh);
                std::snprintf(ab, sizeof ab, "el %.0f", static_cast<double>(ly[0].el));
                drawCtrlBox(g, sx, sy, sw, sh, isEditing(DragGlobalEl) ? typingDisplay() : ab,
                            drag_mode_ == DragGlobalEl || isEditing(DragGlobalEl), c_accent, 7.5f);
                globalCtrlSlot(s++, W, y_ctrl, sx, sy, sw, sh);
                std::snprintf(ab, sizeof ab, "r %.1f", static_cast<double>(ly[0].dist));
                drawCtrlBox(g, sx, sy, sw, sh, isEditing(DragGlobalRho) ? typingDisplay() : ab,
                            drag_mode_ == DragGlobalRho || isEditing(DragGlobalRho), c_accent, 7.5f);
            }
            const float nfsz = kAmb ? 7.5f : 8.0f;
            globalCtrlSlot(s++, W, y_ctrl, sx, sy, sw, sh);
            drawCtrlBox(g, sx, sy, sw, sh, isEditing(DragGlobalAtk) ? typingDisplay() : "atk " + fmtMs(ly[0].attack_ms),
                        drag_mode_ == DragGlobalAtk || isEditing(DragGlobalAtk), c_accent, nfsz);
            globalCtrlSlot(s++, W, y_ctrl, sx, sy, sw, sh);
            drawCtrlBox(g, sx, sy, sw, sh, isEditing(DragGlobalJit) ? typingDisplay() : "jit " + fmtMs(ly[0].jit_ms),
                        drag_mode_ == DragGlobalJit || isEditing(DragGlobalJit), c_accent, nfsz);
            globalCtrlSlot(s++, W, y_ctrl, sx, sy, sw, sh);
            drawCtrlBox(g, sx, sy, sw, sh, isEditing(DragGlobalRel) ? typingDisplay() : "rel " + fmtMs(ly[0].release_ms),
                        drag_mode_ == DragGlobalRel || isEditing(DragGlobalRel), c_accent, nfsz);
            globalCtrlSlot(s++, W, y_ctrl, sx, sy, sw, sh);
            drawCtrlBox(g, sx, sy, sw, sh, isEditing(DragGlobalGr) ? typingDisplay() : "gr " + fmtMs(ly[0].grain_ms),
                        drag_mode_ == DragGlobalGr || isEditing(DragGlobalGr), c_accent, nfsz);
        }

        if (has_layers) {
            float y_hdr, y_rows, avail_h, row_h, table_w;
            int vis_layers, max_scroll;
            layerTableMetrics(W, H, y_ctrl, y_hdr, y_rows, avail_h, row_h, vis_layers, max_scroll, table_w);

            static const char* const kAmbCols[8] = {"atk", "rel", "azi", "el", "rho", "gr", "jit", "pitch"};
            static const char* const kPlainCols[5] = {"atk", "rel", "gr", "jit", "pitch"};
            const int ncols = kAmb ? 8 : 5;
            g.setColor(c_dim);
            this->drawTextCY(g, "L", 12.0f, y_hdr + 6.0f, 20.0f, 7.5f);
            for (int c = 0; c < ncols; ++c) {
                float cx, cy, cw, ch;
                layerCellRect(c, y_hdr, 12.0f, table_w, cx, cy, cw, ch);
                g.setColor(c_dim);
                this->drawTextCY(g, kAmb ? kAmbCols[c] : kPlainCols[c], cx + 2.0f, y_hdr + 6.0f, cw - 4.0f, 7.5f);
            }

            for (int row = 0; row < vis_layers; ++row) {
                const int i = scroll_row_ + row;
                if (i >= nlayers) break;
                const float ry = y_rows + static_cast<float>(row) * row_h;
                const gramsci::Color lc = layerColor(i);
                const int st = eng[i].state();
                const bool active = st != sus::Engine::kIdle;

                // row background & left color stripe
                g.setColor(active ? lc.withAlpha(0.08f) : c_header.withAlpha(0.25f));
                g.fillRoundedRect(8.0f, ry + 0.5f, 28.0f, row_h - 1.0f, 3.0f);
                g.setColor(lc.withAlpha(active ? 0.95f : 0.45f));
                g.fillRoundedRect(8.0f, ry + 1.5f, 3.0f, row_h - 3.0f, 1.5f);

                // active LED + layer number
                const float led_cx = 17.5f, led_cy = ry + row_h * 0.5f, led_r = 3.2f;
                if (ly[i].mute) {
                    g.setColor(c_dim.withAlpha(0.4f));
                    g.fillEllipse(led_cx - led_r, led_cy - led_r, led_r * 2.0f, led_r * 2.0f);
                } else if (st == sus::Engine::kPlaying) {
                    g.setColor(lc);
                    g.fillEllipse(led_cx - led_r, led_cy - led_r, led_r * 2.0f, led_r * 2.0f);
                } else if (st == sus::Engine::kReleasing) {
                    g.setColor(c_warn.withAlpha(0.75f));
                    g.fillEllipse(led_cx - led_r, led_cy - led_r, led_r * 2.0f, led_r * 2.0f);
                    g.setColor(lc);
                    g.strokeEllipse(led_cx - led_r, led_cy - led_r, led_r * 2.0f, led_r * 2.0f, 1.0f);
                } else {
                    g.setColor(c_bg);
                    g.fillEllipse(led_cx - led_r, led_cy - led_r, led_r * 2.0f, led_r * 2.0f);
                    g.setColor(lc.withAlpha(0.45f));
                    g.strokeEllipse(led_cx - led_r, led_cy - led_r, led_r * 2.0f, led_r * 2.0f, 1.0f);
                }
                std::snprintf(buf, sizeof buf, "%d", i);
                g.setColor(active ? lc : c_dim);
                this->drawTextCY(g, buf, 23.0f, led_cy, 13.0f, 8.0f);

                const sus::Params& pr = ly[i];
                for (int c = 0; c < ncols; ++c) {
                    float cx, cy, cw, ch;
                    layerCellRect(c, ry, row_h, table_w, cx, cy, cw, ch);
                    bool dragging = false;
                    if constexpr (kAmb) {
                        if (c == 0) {
                            const bool ed = isEditing(DragLayerAtk, i);
                            dragging = (drag_mode_ == DragLayerAtk && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtMsShort(pr.attack_ms),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else if (c == 1) {
                            const bool ed = isEditing(DragLayerRel, i);
                            dragging = (drag_mode_ == DragLayerRel && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtMsShort(pr.release_ms),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else if (c == 2) {
                            const bool ed = isEditing(DragLayerAz, i);
                            dragging = (drag_mode_ == DragLayerAz && drag_layer_ == i);
                            const float az = (active && pr.motion != sus::kMotionOff && spat_mode == 0) ? eng[i].az() : pr.az;
                            std::snprintf(buf, sizeof buf, "%.0f", static_cast<double>(az));
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : std::string(buf),
                                        dragging || ed || (active && pr.motion != sus::kMotionOff), ed ? c_accent : lc, 7.8f);
                        } else if (c == 3) {
                            const bool ed = isEditing(DragLayerEl, i);
                            dragging = (drag_mode_ == DragLayerEl && drag_layer_ == i);
                            const float el = (active && pr.motion != sus::kMotionOff && spat_mode == 0) ? eng[i].el() : pr.el;
                            std::snprintf(buf, sizeof buf, "%.0f", static_cast<double>(el));
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : std::string(buf),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else if (c == 4) {
                            const bool ed = isEditing(DragLayerRho, i);
                            dragging = (drag_mode_ == DragLayerRho && drag_layer_ == i);
                            const float dist = (active && pr.motion != sus::kMotionOff && spat_mode == 0) ? eng[i].dist() : pr.dist;
                            std::snprintf(buf, sizeof buf, "%.2f", static_cast<double>(dist));
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : std::string(buf),
                                        dragging || ed || (active && pr.motion != sus::kMotionOff), ed ? c_accent : lc, 7.8f);
                        } else if (c == 5) {
                            const bool ed = isEditing(DragLayerGr, i);
                            dragging = (drag_mode_ == DragLayerGr && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtMsShort(pr.grain_ms),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else if (c == 6) {
                            const bool ed = isEditing(DragLayerJit, i);
                            dragging = (drag_mode_ == DragLayerJit && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtMsShort(pr.jit_ms),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else {
                            const bool ed = isEditing(DragLayerPitch, i);
                            dragging = (drag_mode_ == DragLayerPitch && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtPitch(pr.pitch_st),
                                        dragging || ed || std::fabs(pr.pitch_st) > 0.005f, ed ? c_accent : lc, 7.8f);
                        }
                    } else {
                        if (c == 0) {
                            const bool ed = isEditing(DragLayerAtk, i);
                            dragging = (drag_mode_ == DragLayerAtk && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtMsShort(pr.attack_ms),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else if (c == 1) {
                            const bool ed = isEditing(DragLayerRel, i);
                            dragging = (drag_mode_ == DragLayerRel && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtMsShort(pr.release_ms),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else if (c == 2) {
                            const bool ed = isEditing(DragLayerGr, i);
                            dragging = (drag_mode_ == DragLayerGr && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtMsShort(pr.grain_ms),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else if (c == 3) {
                            const bool ed = isEditing(DragLayerJit, i);
                            dragging = (drag_mode_ == DragLayerJit && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtMsShort(pr.jit_ms),
                                        dragging || ed, ed ? c_accent : lc, 7.8f);
                        } else {
                            const bool ed = isEditing(DragLayerPitch, i);
                            dragging = (drag_mode_ == DragLayerPitch && drag_layer_ == i);
                            drawCtrlBox(g, cx, cy, cw, ch, ed ? typingDisplay() : fmtPitch(pr.pitch_st),
                                        dragging || ed || std::fabs(pr.pitch_st) > 0.005f, ed ? c_accent : lc, 7.8f);
                        }
                    }
                }
            }

            if (max_scroll > 0) {
                const float sx = W - 11.0f;
                const float sw = 5.0f;
                g.setColor(c_header.withAlpha(0.55f));
                g.fillRoundedRect(sx, y_rows, sw, avail_h, 2.5f);
                const float thumb_h = std::max(12.0f, avail_h * static_cast<float>(vis_layers) / static_cast<float>(nlayers));
                const float frac = static_cast<float>(scroll_row_) / static_cast<float>(max_scroll);
                const float thumb_y = y_rows + (avail_h - thumb_h) * frac;
                g.setColor(drag_scroll_ ? c_accent : c_dim.withAlpha(0.75f));
                g.fillRoundedRect(sx, thumb_y, sw, thumb_h, 2.5f);
            }
        }

        if constexpr (kAmb) {
            if (menu.open)
                ob::drawMenu(*this, g, W, H, kHeaderH, ob::selectedCode(ord, false), menu.hover, false, badgeColors());
        }

        const float lw = (W - 12.0f) * std::clamp(shown_peak, 0.0f, 1.0f);
        g.setColor(c_border);
        g.fillRect(6.0f, H - 5.0f, W - 12.0f, 2.0f);
        if (lw > 0.5f) {
            g.setColor(shown_peak >= 1.0f ? c_clip : c_meter);
            g.fillRect(6.0f, H - 5.0f, lw, 2.0f);
        }
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    void scrollFromY(float y, float y_rows, float avail_h, int max_scroll) {
        if (max_scroll <= 0 || avail_h <= 1.0f) { scroll_row_ = 0; return; }
        const float frac = std::clamp((y - y_rows) / avail_h, 0.0f, 1.0f);
        scroll_row_ = std::clamp(static_cast<int>(std::lround(frac * static_cast<float>(max_scroll))), 0, max_scroll);
    }

    void mousePressed(float x, float y, int, int mods) {
        drag_mode_ = DragNone;
        potential_drag_ = false;
        dragging_ = false;
        drag_scroll_ = false;
        shift_down_ = (mods & 1) != 0 || shift_key_;
        if (typing_) confirmTyping();
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float top = kAmb ? kHeaderH : ((!expanded || H >= 80.0f) ? kHeaderH : 0.0f);
        if (top > 0.0f && y < top && (!expanded || x >= W - 20.0f)) {
            setExpanded(!expanded);
            return;
        }
        if constexpr (kAmb) {
            if (menu.open) {
                pressMenu(x, y);
                return;
            }
            if (y < kHeaderH && badgeAt(W).contains(x, y)) {
                openMenu(true);
                return;
            }
            if (y < kHeaderH && spatBox(W).contains(x, y)) {
                spat_mode = spat_mode == 0 ? 1 : 0;
                if (spat_mode == 0) sc_full_dirty = true;
                repaint(gramsci::LAYER_MAIN);
                return;
            }
        }
        const bool has_ctrl = expanded && H >= top + 28.0f;
        const bool has_layers = expanded && H >= top + 64.0f;
        if (!has_ctrl) return;

        auto beginCell = [&](int hit_mode, int hit_layer) {
            const double now = clock_getlogicaltime();
            const bool dbl = (clock_gettimesince(last_press_t_) < 350.0) &&
                             (last_press_mode_ == hit_mode) && (last_press_layer_ == hit_layer);
            last_press_t_ = now;
            last_press_mode_ = hit_mode;
            last_press_layer_ = hit_layer;
            if (dbl) {
                applyCellValue(hit_mode, hit_layer, cellDefault(hit_mode));
                return;
            }
            drag_mode_ = static_cast<DragMode>(hit_mode);
            drag_layer_ = hit_layer;
            drag_x0_ = x;
            drag_y0_ = y;
            drag_v0_ = cellValue(hit_mode, hit_layer);
            potential_drag_ = true;
            dragging_ = false;
            repaint(gramsci::LAYER_MAIN);
        };

        const float y_ctrl = has_layers ? (top + 3.0f) : (H - 26.0f);
        const int nslots = kAmb ? 11 : 8;
        for (int s = 0; s < nslots; ++s) {
            float sx, sy, sw, sh;
            globalCtrlSlot(s, W, y_ctrl, sx, sy, sw, sh);
            if (x >= sx && x <= sx + sw && y >= sy && y <= sy + sh) {
                if (s == 0) {
                    const int idx = pickNextLayer(next_circ);
                    doTrigger(idx);
                    repaint(gramsci::LAYER_MAIN);
                } else if (s == 1) {
                    releaseNewest();
                    repaint(gramsci::LAYER_MAIN);
                } else if (s == 2) {
                    releaseOldest();
                    repaint(gramsci::LAYER_MAIN);
                } else if (s == 3) {
                    setParam("release", 0, nullptr);
                    repaint(gramsci::LAYER_MAIN);
                } else if constexpr (kAmb) {
                    if (s == 4) beginCell(DragGlobalAz, -1);
                    else if (s == 5) beginCell(DragGlobalEl, -1);
                    else if (s == 6) beginCell(DragGlobalRho, -1);
                    else if (s == 7) beginCell(DragGlobalAtk, -1);
                    else if (s == 8) beginCell(DragGlobalJit, -1);
                    else if (s == 9) beginCell(DragGlobalRel, -1);
                    else if (s == 10) beginCell(DragGlobalGr, -1);
                } else {
                    if (s == 4) beginCell(DragGlobalAtk, -1);
                    else if (s == 5) beginCell(DragGlobalJit, -1);
                    else if (s == 6) beginCell(DragGlobalRel, -1);
                    else if (s == 7) beginCell(DragGlobalGr, -1);
                }
                return;
            }
        }
        if (!has_layers) return;
        float y_hdr, y_rows, avail_h, row_h, table_w;
        int vis_layers, max_scroll;
        layerTableMetrics(W, H, y_ctrl, y_hdr, y_rows, avail_h, row_h, vis_layers, max_scroll, table_w);

        if (max_scroll > 0 && x >= W - 14.0f && y >= y_rows && y <= y_rows + avail_h) {
            drag_scroll_ = true;
            scrollFromY(y, y_rows, avail_h, max_scroll);
            repaint(gramsci::LAYER_MAIN);
            return;
        }

        for (int row = 0; row < vis_layers; ++row) {
            const int i = scroll_row_ + row;
            if (i >= nlayers) break;
            const float ry = y_rows + static_cast<float>(row) * row_h;
            if (y < ry || y > ry + row_h) continue;
            if (x >= 8.0f && x <= 36.0f) {
                if (eng[i].state() == sus::Engine::kPlaying) want_release.fetch_or(1u << i);
                else doTrigger(i);
                repaint(gramsci::LAYER_MAIN);
                return;
            }
            const int ncols = kAmb ? 8 : 5;
            for (int c = 0; c < ncols; ++c) {
                float cx, cy, cw, ch;
                layerCellRect(c, ry, row_h, table_w, cx, cy, cw, ch);
                if (x >= cx && x <= cx + cw && y >= cy && y <= cy + ch) {
                    DragMode m = DragNone;
                    if constexpr (kAmb) {
                        if (c == 0) m = DragLayerAtk;
                        else if (c == 1) m = DragLayerRel;
                        else if (c == 2) m = DragLayerAz;
                        else if (c == 3) m = DragLayerEl;
                        else if (c == 4) m = DragLayerRho;
                        else if (c == 5) m = DragLayerGr;
                        else if (c == 6) m = DragLayerJit;
                        else m = DragLayerPitch;
                    } else {
                        if (c == 0) m = DragLayerAtk;
                        else if (c == 1) m = DragLayerRel;
                        else if (c == 2) m = DragLayerGr;
                        else if (c == 3) m = DragLayerJit;
                        else m = DragLayerPitch;
                    }
                    beginCell(m, i);
                    return;
                }
            }
        }
    }

    void mouseDragged(float, float y, float, float, int mods) {
        shift_down_ = (mods & 1) != 0 || shift_key_;
        if (drag_scroll_) {
            const float W = static_cast<float>(width()), H = static_cast<float>(height());
            const float top = kAmb ? kHeaderH : (H >= 80.0f ? 18.0f : 0.0f);
            const float y_ctrl = top + 3.0f;
            float y_hdr, y_rows, avail_h, row_h, table_w;
            int vis_layers, max_scroll;
            layerTableMetrics(W, H, y_ctrl, y_hdr, y_rows, avail_h, row_h, vis_layers, max_scroll, table_w);
            scrollFromY(y, y_rows, avail_h, max_scroll);
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (drag_mode_ == DragNone) return;
        if (potential_drag_ && std::fabs(drag_y0_ - y) > 3.0f) {
            dragging_ = true;
            potential_drag_ = false;
        }
        if (!dragging_) return;
        const float dy = drag_y0_ - y;
        const float fine = shift_down_ ? 0.1f : 1.0f;
        const float step_ms = std::max(shift_down_ ? 0.1f : 1.0f, drag_v0_ * 0.015f * fine);
        switch (drag_mode_) {
            case DragGlobalAtk:
                applyCellValue(DragGlobalAtk, -1, std::round(drag_v0_ + dy * step_ms));
                break;
            case DragGlobalJit:
                applyCellValue(DragGlobalJit, -1, std::round(drag_v0_ + dy * step_ms));
                break;
            case DragGlobalRel:
                applyCellValue(DragGlobalRel, -1, std::round(drag_v0_ + dy * step_ms));
                break;
            case DragGlobalGr:
                applyCellValue(DragGlobalGr, -1, std::round(drag_v0_ + dy * step_ms));
                break;
            case DragGlobalAz:
                applyCellValue(DragGlobalAz, -1, drag_v0_ + dy * (shift_down_ ? 0.1f : 1.0f));
                break;
            case DragGlobalEl:
                applyCellValue(DragGlobalEl, -1, drag_v0_ + dy * (shift_down_ ? 0.1f : 1.0f));
                break;
            case DragGlobalRho:
                applyCellValue(DragGlobalRho, -1, drag_v0_ + dy * (shift_down_ ? 0.002f : 0.02f));
                break;
            case DragLayerAtk:
                applyCellValue(DragLayerAtk, drag_layer_, std::round(drag_v0_ + dy * step_ms));
                break;
            case DragLayerRel:
                applyCellValue(DragLayerRel, drag_layer_, std::round(drag_v0_ + dy * step_ms));
                break;
            case DragLayerAz:
                applyCellValue(DragLayerAz, drag_layer_, drag_v0_ + dy * (shift_down_ ? 0.1f : 1.0f));
                break;
            case DragLayerEl:
                applyCellValue(DragLayerEl, drag_layer_, drag_v0_ + dy * (shift_down_ ? 0.1f : 1.0f));
                break;
            case DragLayerRho:
                applyCellValue(DragLayerRho, drag_layer_, drag_v0_ + dy * (shift_down_ ? 0.002f : 0.02f));
                break;
            case DragLayerGr:
                applyCellValue(DragLayerGr, drag_layer_, std::round(drag_v0_ + dy * step_ms));
                break;
            case DragLayerJit:
                applyCellValue(DragLayerJit, drag_layer_, std::round(drag_v0_ + dy * step_ms));
                break;
            case DragLayerPitch:
                // gr.numbox-like continuous pitch control (no 0.5 snap; Shift for fine)
                applyCellValue(DragLayerPitch, drag_layer_, drag_v0_ + dy * (shift_down_ ? 0.01f : 0.1f));
                break;
            default:
                break;
        }
    }

    void mouseUp(float, float, int, int) {
        if (drag_scroll_) {
            drag_scroll_ = false;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (potential_drag_ && !dragging_ && drag_mode_ != DragNone) {
            const int m = drag_mode_;
            const int l = drag_layer_;
            potential_drag_ = false;
            drag_mode_ = DragNone;
            startTyping(m, l);
            return;
        }
        potential_drag_ = false;
        dragging_ = false;
        if (drag_mode_ != DragNone) {
            drag_mode_ = DragNone;
            repaint(gramsci::LAYER_MAIN);
        }
    }

private:
    std::string readDollarZero() {
        t_glist* cnv = canvas();
        if (!cnv) cnv = canvas_getcurrent();
        if (!cnv) return "0";
        t_symbol* z = canvas_realizedollar(cnv, gensym("$0"));
        return z && z->s_name ? z->s_name : "0";
    }

    t_atom scratch_atom_;
};

extern "C" void setup_gr0x2esustain_tilde(void) {
    GrSustain<false>::registerClass("gr.sustain~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
extern "C" void setup_gr0x2esustain0x7e(void) { setup_gr0x2esustain_tilde(); }

#ifdef GR_SUSTAIN_AMB
extern "C" void setup_gr0x2eamb0x2esustain_tilde(void) {
    GrSustain<true>::registerClass("gr.amb.sustain~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
extern "C" void setup_gr0x2eamb0x2esustain0x7e(void) { setup_gr0x2eamb0x2esustain_tilde(); }
#endif
