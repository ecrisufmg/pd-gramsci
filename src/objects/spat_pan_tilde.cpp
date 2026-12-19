/**
 * @file spat_pan_tilde.cpp
 * @brief gr.spat.pan~ - multichannel panning engine (VBAP 2D/3D, DBAP 2D/3D, pairwise ring), no GUI
 *
 * Inlet 0 accepts a multichannel signal (channel i = source i, 0..127) and control messages:
 *   Sources:  pos <i> <az> <el> [rho [ms [curve [p1 [p2]]]]], polar <i> <az> <rho> [ms ...],
 *             azi/elev/rho ..., spread <i|all> <0..1>, active <i|all> <0|1>, stop, reset
 *   Speakers: layout <name>, ring <n> [offset] [el], speakers <az el ...>, speakers3d <az el r ...>,
 *             speaker <i> <az> <el> [r], imaginary clear | <az> <el> [gain], route auto|<ch...>,
 *             weight <i|all> <w>, weights <w0 ...>
 *   Params:   law vbap|dbap|pair, dim auto|2d|3d, rolloff <dB>, blur <v>, att <dB>, gain <linear>,
 *             ramp <ms>, linems <ms>, easing <name> [p1 [p2]], info, dump
 *
 * Outlet 0 emits multichannel loudspeaker feeds (or individual outlets with @split 1); channels skipped by
 * fixed-route layouts (e.g. channel 3 LFE in 5.1) remain silent. Outlet 1 emits info/dump/fallback messages.
 */

#include "m_pd.h"
#include "gr_amb.h"
#include "gr_amb_design.h"
#include "gr_bass.h"
#include "gr_panlaw.h"
#include "gr_ramp.h"
#include "gr_scene.h"
#include "gr_spk.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <set>
#include <string>
#include <vector>

namespace {

namespace amb = gramsci::amb;
namespace panlaw = gramsci::panlaw;
namespace spk = gramsci::spk;

constexpr int kMaxSources = 128;
constexpr int kMaxOutputs = 256;
constexpr const char* kObj = "gr.spat.pan~";

enum class Law { Dbap = 0, Vbap = 1, Pair = 2 };
enum class Dim { Auto = 0, Dim2D = 1, Dim3D = 2 };
enum Param { kAzi = 0, kElev = 1, kRho = 2, kSpread = 3 };

const char* lawName(Law l) {
    switch (l) {
        case Law::Vbap: return "vbap";
        case Law::Pair: return "pair";
        default:        return "dbap";
    }
}

const char* dimName(Dim d) {
    switch (d) {
        case Dim::Dim2D: return "2d";
        case Dim::Dim3D: return "3d";
        default:         return "auto";
    }
}

bool parseLaw(const std::string& s, Law& out) {
    if (s == "dbap") { out = Law::Dbap; return true; }
    if (s == "vbap") { out = Law::Vbap; return true; }
    if (s == "pair") { out = Law::Pair; return true; }
    return false;
}

bool parseDim(const std::string& s, Dim& out) {
    if (s == "auto") { out = Dim::Auto; return true; }
    if (s == "2d") { out = Dim::Dim2D; return true; }
    if (s == "3d") { out = Dim::Dim3D; return true; }
    return false;
}

struct SourceState {
    gramsci::ParamRamp p[4];   // kAzi, kElev, kRho, kSpread
    gramsci::ParamRamp act;    // 0..1 linear activity fade
    bool dirty = true;
    bool unlisted = false;   // muted because the scene has no source for this channel

    SourceState() { reset(); }

    void reset() {
        p[kAzi].setImmediate(0.0f);
        p[kElev].setImmediate(0.0f);
        p[kRho].setImmediate(1.0f);
        p[kSpread].setImmediate(0.0f);
        act.setImmediate(1.0f);
        dirty = true;
        unlisted = false;
    }

    void stop() {
        for (auto& r : p) r.stop();
        act.stop();
    }

    bool isDefault() const {
        return !p[kAzi].active && !p[kElev].active && !p[kRho].active && !p[kSpread].active && !act.active &&
               p[kAzi].cur == 0.0f && p[kElev].cur == 0.0f && p[kRho].cur == 1.0f &&
               p[kSpread].cur == 0.0f && act.cur == 1.0f;
    }
};

struct SpatPan;

struct State {
    t_canvas* canvas = nullptr;
    bool initializing = true;

    // speaker setup
    std::vector<spk::Speaker> speakers;
    std::string layout_name = "quad";
    std::vector<int> route;

    // panning parameters
    Law law = Law::Dbap;
    Dim dim = Dim::Auto;
    float rolloff_db = 6.0f;
    float blur = 0.1f;
    float att_db = 6.0f;
    float master_gain = 1.0f;
    float ramp_ms = 20.0f;
    float default_line_ms = 0.0f;
    std::string default_easing = "linear";
    float default_p1 = 0.0f;
    float default_p2 = 0.0f;
    bool split_out = false;
    t_symbol* preset_name = nullptr;

    // cached real speakers for perform() (zero allocs on audio thread)
    int real_count = 0;
    std::array<int, panlaw::kMaxSpeakers> spk_ch{};
    std::array<spk::Vec3f, panlaw::kMaxSpeakers> spk_pts{};
    std::array<float, panlaw::kMaxSpeakers> spk_weight{};
    panlaw::Circle circle2d;
    panlaw::VbapHull hull3d;
    bool hull_dirty = true;
    bool use_3d = false;
    bool vbap_fallback = false;
    bool fallback_warned = false;
    bool elevated_warned = false;
    int desired_nout = 4;

    // DSP
    double sr = 48000.0;
    int block = 64;
    bool dsp_started = false;
    int nin = 1;
    int dsp_nout = 0;
    t_sample* in_audio = nullptr;
    std::vector<t_sample*> out_vecs;
    std::vector<t_sample> audio_scratch;
    std::vector<t_outlet*> signal_outlets;
    t_outlet* info = nullptr;

    std::array<SourceState, kMaxSources> sources{};
    std::array<std::array<float, panlaw::kMaxSpeakers>, kMaxSources> cur_gains{};
    std::array<std::array<float, panlaw::kMaxSpeakers>, kMaxSources> tgt_gains{};
    std::array<float, panlaw::kMaxSpeakers> tmp_gains{};
    std::array<uint8_t, kMaxSources> gains_valid{};
    int spk_ramp_rem = 0;
    bool reinterpolate_all = false;

    // subwoofer and bass management
    int sub_channel = -1;
    double sub_freq = 80.0;
    float sub_gain = 1.0f;
    bool bass_manage = false;
    gramsci::bass::Crossover lowpass;
    std::array<gramsci::bass::Crossover, kMaxOutputs> highpass{};
    std::vector<t_sample> sub_buf;
    std::array<float, kMaxSources> cur_sub_gain{};
    std::array<uint8_t, kMaxSources> sub_gain_valid{};

    t_clock* hull_clock = nullptr;
    gramsci::scene::Client* scene = nullptr;
    gramsci::scene::LinkSync link_sync;
    std::vector<spk::Speaker> scene_spk;
    std::string initial_scene;
    bool spk_explicit = false;
    bool spk_rejected_warned = false;
};

struct SpatPan {
    t_object obj;
    t_float dummy_f;
    State st;
};

t_class* spat_pan_class = nullptr;

std::string atomText(const t_atom& a) {
    char buf[128];
    if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
    if (a.a_type == A_FLOAT) {
        std::snprintf(buf, sizeof buf, "%g", static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a))));
        return buf;
    }
    return "";
}

t_atom fAtom(double v) {
    t_atom a;
    SETFLOAT(&a, static_cast<t_float>(v));
    return a;
}

t_atom sAtom(const char* v) {
    t_atom a;
    SETSYMBOL(&a, gensym(v));
    return a;
}

std::vector<int> resolveChannels(const State& st) {
    std::vector<const spk::Speaker*> real;
    for (const auto& s : st.speakers)
        if (!s.imaginary) real.push_back(&s);
    const int nr = static_cast<int>(real.size());
    std::vector<int> out(static_cast<size_t>(nr), 0);
    if (static_cast<int>(st.route.size()) == nr) {
        for (int i = 0; i < nr; ++i) out[static_cast<size_t>(i)] = std::clamp(st.route[static_cast<size_t>(i)], 0, kMaxOutputs - 1);
        return out;
    }
    std::set<int> taken;
    for (int i = 0; i < nr; ++i)
        if (real[static_cast<size_t>(i)]->channel >= 0) taken.insert(real[static_cast<size_t>(i)]->channel);
    int nextFree = 0;
    for (int i = 0; i < nr; ++i) {
        const int fixed = real[static_cast<size_t>(i)]->channel;
        if (fixed >= 0) {
            out[static_cast<size_t>(i)] = fixed;
        } else {
            while (taken.count(nextFree)) ++nextFree;
            out[static_cast<size_t>(i)] = nextFree;
            taken.insert(nextFree++);
        }
    }
    return out;
}

std::vector<spk::Speaker> speakersWithRoute(const State& st) {
    auto out = st.speakers;
    const auto chans = resolveChannels(st);
    int r = 0;
    for (auto& s : out) {
        if (!s.imaginary && r < static_cast<int>(chans.size())) s.channel = chans[static_cast<size_t>(r++)];
    }
    return out;
}

float targetVal(const gramsci::ParamRamp& r) { return r.active ? r.target : r.cur; }

std::vector<spk::Source> collectSources(const State& st) {
    const int n = std::clamp(st.nin, 1, kMaxSources);
    std::vector<spk::Source> out(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        const auto& s = st.sources[static_cast<size_t>(i)];
        out[static_cast<size_t>(i)].az = spk::wrap180(targetVal(s.p[kAzi]));
        out[static_cast<size_t>(i)].el = targetVal(s.p[kElev]);
        out[static_cast<size_t>(i)].r = targetVal(s.p[kRho]);
        out[static_cast<size_t>(i)].spread = targetVal(s.p[kSpread]);
        out[static_cast<size_t>(i)].active = targetVal(s.act) >= 0.5f;
    }
    return out;
}

void rebuildSpeakerCache(SpatPan* x, bool immediateHull, bool rampChange = true);

void publishSourceIdx(State& st, int ch, float ms = 0.0f) {
    if (st.initializing || !st.scene || ch < 0 || ch >= kMaxSources) return;
    const auto& s = st.sources[static_cast<size_t>(ch)];
    st.scene->publishSourceOne(ch, spk::wrap180(targetVal(s.p[kAzi])), targetVal(s.p[kElev]),
                               targetVal(s.p[kRho]), targetVal(s.p[kSpread]), targetVal(s.act) >= 0.5f, ms,
                               st.default_easing.c_str());
}

void publishSpeakersToScene(const State& st) {
    if (!st.initializing && st.scene) st.scene->publishSpeakers(speakersWithRoute(st));
}

bool rejectSpkIfEditor(SpatPan* x) {
    if (x->st.initializing || !x->st.scene) return false;
    if (x->st.scene->joined() && x->st.scene->hasEditor()) {
        if (!x->st.spk_rejected_warned) {
            x->st.spk_rejected_warned = true;
            pd_error(x, "%s: speakers in scene '%s' are managed by gr.spat.speakers",
                     kObj, x->st.scene->scene_name.c_str());
        }
        return true;
    }
    return false;
}

void applySceneSpeakers(SpatPan* x) {
    State& st = x->st;
    st.speakers = st.scene_spk;
    st.layout_name = "custom";
    std::vector<int> nextRoute;
    bool customRoute = false;
    int r = 0;
    for (const auto& s : st.speakers) {
        if (s.imaginary) continue;
        const int ch = s.channel >= 0 ? s.channel : r;
        if (s.channel >= 0 && s.channel != r) customRoute = true;
        nextRoute.push_back(ch);
        ++r;
    }
    if (customRoute) st.route = std::move(nextRoute);
    else st.route.clear();
    st.fallback_warned = false;
    st.elevated_warned = false;
    rebuildSpeakerCache(x, false, true);
}

void sendInfo(SpatPan* x, const char* sel, const std::vector<t_atom>& args) {
    if (x->st.info)
        outlet_anything(x->st.info, gensym(sel), static_cast<int>(args.size()), const_cast<t_atom*>(args.data()));
}

void updateVbapStatus(SpatPan* x, bool notify) {
    State& st = x->st;
    const bool wants3D = st.use_3d && st.law == Law::Vbap;
    const bool nowFallback = wants3D && (!st.hull3d.valid || st.hull3d.hull.realCount != st.real_count);
    const bool changed = nowFallback != st.vbap_fallback;
    st.vbap_fallback = nowFallback;
    if (st.vbap_fallback && !st.fallback_warned) {
        st.fallback_warned = true;
        pd_error(x, "%s: VBAP triangulation failed; falling back to DBAP", kObj);
    }
    if (!st.vbap_fallback) st.fallback_warned = false;
    if (notify && (changed || st.vbap_fallback) && !st.initializing) {
        sendInfo(x, "fallback", {fAtom(st.vbap_fallback ? 1 : 0)});
    }
}

void rebuildHullNow(SpatPan* x) {
    State& st = x->st;
    panlaw::rebuildHull(st.speakers, st.hull3d);
    st.hull_dirty = false;
    st.reinterpolate_all = true;
    for (auto& s : st.sources) s.dirty = true;
    if (st.dsp_started && st.ramp_ms > 0.0f)
        st.spk_ramp_rem = std::max(1, static_cast<int>(std::llround(static_cast<double>(st.ramp_ms) * 0.001 * st.sr)));
    updateVbapStatus(x, true);
}

void designCrossovers(State& st, bool resetState) {
    st.lowpass.design(false, st.sub_freq, st.sr);
    for (auto& f : st.highpass) f.design(true, st.sub_freq, st.sr);
    if (resetState) {
        st.lowpass.reset();
        for (auto& f : st.highpass) f.reset();
    }
}

void onHullClock(SpatPan* x) {
    if (x->st.hull_dirty) rebuildHullNow(x);
}

void rebuildSpeakerCache(SpatPan* x, bool immediateHull, bool rampChange) {
    State& st = x->st;
    const auto chans = resolveChannels(st);
    int rc = 0;
    bool hasImag = false;
    bool hasElev = false;
    for (const auto& s : st.speakers) {
        if (s.imaginary) { hasImag = true; continue; }
        if (rc >= panlaw::kMaxSpeakers) break;
        if (std::abs(s.el) > spk::kPlaneElevation) hasElev = true;
        st.spk_ch[static_cast<size_t>(rc)] = chans[static_cast<size_t>(rc)];
        st.spk_pts[static_cast<size_t>(rc)] = spk::toWorld(s.az, s.el, s.r);
        st.spk_weight[static_cast<size_t>(rc)] = std::max(0.0f, s.weight);
        ++rc;
    }
    st.real_count = rc;

    int maxCh = 0;
    for (int i = 0; i < rc; ++i) maxCh = std::max(maxCh, st.spk_ch[static_cast<size_t>(i)]);
    int wanted = std::max(1, rc > 0 ? maxCh + 1 : 1);
    if (st.sub_channel >= 0) wanted = std::min(kMaxOutputs, std::max(wanted, st.sub_channel + 1));
    st.desired_nout = wanted;

    if (st.dim == Dim::Dim3D) st.use_3d = true;
    else if (st.dim == Dim::Dim2D) st.use_3d = false;
    else st.use_3d = hasImag || hasElev;

    st.circle2d.clear();
    int elevCount = 0;
    for (int i = 0, spkIdx = 0; spkIdx < static_cast<int>(st.speakers.size()) && i < rc; ++spkIdx) {
        const auto& s = st.speakers[static_cast<size_t>(spkIdx)];
        if (s.imaginary) continue;
        if (std::abs(s.el) <= spk::kPlaneElevation) st.circle2d.add(s.az, i);
        else ++elevCount;
        ++i;
    }
    if (st.circle2d.n == 0 && rc > 0) {
        for (int i = 0, spkIdx = 0; spkIdx < static_cast<int>(st.speakers.size()) && i < rc; ++spkIdx) {
            const auto& s = st.speakers[static_cast<size_t>(spkIdx)];
            if (s.imaginary) continue;
            st.circle2d.add(s.az, i++);
        }
    }
    st.circle2d.sort();

    if (!st.use_3d && st.law != Law::Dbap && elevCount > 0 && !st.elevated_warned && !st.initializing) {
        st.elevated_warned = true;
        pd_error(x, "%s: ignoring speakers outside the horizontal plane in %s 2d mode", kObj, lawName(st.law));
    }

    if (st.use_3d && st.law == Law::Vbap) {
        st.hull_dirty = true;
        if (immediateHull || !st.dsp_started) {
            clock_unset(st.hull_clock);
            rebuildHullNow(x);
        } else {
            clock_delay(st.hull_clock, 50.0);
        }
    } else {
        updateVbapStatus(x, !st.initializing);
    }

    for (auto& s : st.sources) s.dirty = true;
    st.reinterpolate_all = true;
    if (rampChange && st.dsp_started && st.ramp_ms > 0.0f) {
        st.spk_ramp_rem = std::max(1, static_cast<int>(std::llround(static_cast<double>(st.ramp_ms) * 0.001 * st.sr)));
    } else if (!st.dsp_started) {
        st.gains_valid.fill(0);
        st.sub_gain_valid.fill(0);
        st.spk_ramp_rem = 0;
    }

    if (st.dsp_started && !st.initializing && st.desired_nout != st.dsp_nout) {
        if (st.split_out && st.desired_nout > static_cast<int>(st.signal_outlets.size())) {
            pd_error(x, "%s: with @split the object keeps its %d outlets; create it again for %d channels",
                     kObj, static_cast<int>(st.signal_outlets.size()), st.desired_nout);
            st.dsp_nout = st.desired_nout;
        } else if (!st.split_out) {
            canvas_update_dsp();
        }
    }
}

void evalSourceGains(const State& st, float az, float el, float rho, float spread, float active, float* out) {
    const int m = st.real_count;
    if (m <= 0) return;
    if (active <= 0.0f || st.master_gain == 0.0f) {
        std::fill(out, out + m, 0.0f);
        return;
    }
    const float spr = std::clamp(spread, 0.0f, 1.0f);
    const float r = std::max(0.0f, rho);

    if (st.law == Law::Dbap) {
        const spk::Vec3f p = spk::toWorld(az, el, r);
        const float att = panlaw::distanceGain(r, st.att_db);
        panlaw::dbap3D(st.spk_pts.data(), st.spk_weight.data(), m, p,
                       static_cast<double>(st.rolloff_db), static_cast<double>(st.blur) + spr, att, out);
    } else if (st.use_3d && st.law == Law::Vbap) {
        const spk::Source src{az, el, r, spr, "", true};
        if (!panlaw::vbap3D(src, st.hull3d, m, st.att_db, out)) {
            const spk::Vec3f p = spk::toWorld(az, el, r);
            const float att = panlaw::distanceGain(r, st.att_db);
            panlaw::dbap3D(st.spk_pts.data(), st.spk_weight.data(), m, p,
                           static_cast<double>(st.rolloff_db), static_cast<double>(st.blur) + spr, att, out);
        }
    } else {
        const bool vbapRing = (st.law == Law::Vbap);
        panlaw::ring(st.circle2d, vbapRing, az, spr, r, m, out);
        const float att = panlaw::distanceGain(r, st.att_db);
        if (att != 1.0f)
            for (int i = 0; i < m; ++i) out[i] *= att;
    }

    const float scale = st.master_gain * active;
    if (scale != 1.0f)
        for (int i = 0; i < m; ++i) out[i] *= scale;
}

bool isSilentBlock(const t_sample* v, int n) {
    for (int i = 0; i < n; ++i)
        if (v[i] != 0) return false;
    return true;
}

// ---------------------------------------------------------------- DSP (zero allocs)

t_int* perform(t_int* w) {
    SpatPan* x = reinterpret_cast<SpatPan*>(w[1]);
    State& st = x->st;
    const int n = st.block;
    const int nin = std::min(st.nin, kMaxSources);
    const int nout = static_cast<int>(st.out_vecs.size());
    const int m = st.real_count;

    std::memcpy(st.audio_scratch.data(), st.in_audio, static_cast<size_t>(nin * n) * sizeof(t_sample));
    for (t_sample* o : st.out_vecs) std::memset(o, 0, static_cast<size_t>(n) * sizeof(t_sample));
    if (m <= 0 || nout <= 0) return w + 2;

    const float spkFrac = st.spk_ramp_rem > 0 ? std::min(1.0f, static_cast<float>(n) / st.spk_ramp_rem) : 1.0f;
    const bool spkArrived = st.spk_ramp_rem > 0 && st.spk_ramp_rem <= n;
    const float invN = 1.0f / static_cast<float>(n);

    for (int c = 0; c < nin; ++c) {
        SourceState& src = st.sources[static_cast<size_t>(c)];
        const bool sa = src.p[kAzi].step(n);
        const bool se = src.p[kElev].step(n);
        const bool sr = src.p[kRho].step(n);
        const bool ss = src.p[kSpread].step(n);
        const bool sac = src.act.step(n);
        if (sa) src.p[kAzi].cur = spk::wrap180(src.p[kAzi].cur);

        float* gCur = st.cur_gains[static_cast<size_t>(c)].data();
        float* gTgt = st.tgt_gains[static_cast<size_t>(c)].data();
        const bool needRecompute = src.dirty || sa || se || sr || ss || sac || st.reinterpolate_all ||
                                   !st.gains_valid[static_cast<size_t>(c)];

        if (needRecompute) {
            evalSourceGains(st, src.p[kAzi].cur, src.p[kElev].cur, src.p[kRho].cur,
                            src.p[kSpread].cur, src.act.cur, st.tmp_gains.data());
            std::memcpy(gTgt, st.tmp_gains.data(), static_cast<size_t>(m) * sizeof(float));
            src.dirty = false;
        }

        if (!st.gains_valid[static_cast<size_t>(c)]) {
            std::memcpy(gCur, gTgt, static_cast<size_t>(m) * sizeof(float));
            st.gains_valid[static_cast<size_t>(c)] = 1;
        }

        const t_sample* inC = st.audio_scratch.data() + static_cast<size_t>(c * n);
        const bool silent = isSilentBlock(inC, n);

        const float frac = st.spk_ramp_rem > 0 ? spkFrac : 1.0f;
        const bool snapEnd = (st.spk_ramp_rem == 0) || spkArrived;

        for (int s = 0; s < m; ++s) {
            const float g0 = gCur[s];
            const float g1 = snapEnd ? gTgt[s] : (g0 + (gTgt[s] - g0) * frac);
            gCur[s] = g1;
            const int outCh = st.spk_ch[static_cast<size_t>(s)];
            if (silent || outCh < 0 || outCh >= nout || (g0 == 0.0f && g1 == 0.0f)) continue;
            t_sample* out = st.out_vecs[static_cast<size_t>(outCh)];
            if (g0 == g1) {
                for (int i = 0; i < n; ++i) out[i] += inC[i] * g0;
            } else {
                const float step = (g1 - g0) * invN;
                float g = g0;
                for (int i = 0; i < n; ++i) {
                    g += step;
                    out[i] += inC[i] * g;
                }
            }
        }
    }

    st.reinterpolate_all = false;
    if (st.sub_channel >= 0 && st.sub_channel < nout && nin > 0) {
        if (st.bass_manage) {
            for (int s = 0; s < m; ++s) {
                const int ch = st.spk_ch[static_cast<size_t>(s)];
                bool unique = ch >= 0 && ch < nout && ch != st.sub_channel;
                for (int q = 0; q < s && unique; ++q)
                    unique = st.spk_ch[static_cast<size_t>(q)] != ch;
                if (unique) st.highpass[static_cast<size_t>(ch)].process(st.out_vecs[static_cast<size_t>(ch)], n);
            }
        }
        t_sample* sub = st.sub_buf.data();
        std::memset(sub, 0, static_cast<size_t>(n) * sizeof(t_sample));
        const float frac = st.spk_ramp_rem > 0 ? spkFrac : 1.0f;
        const bool snapEnd = (st.spk_ramp_rem == 0) || spkArrived;
        for (int c = 0; c < nin; ++c) {
            const SourceState& src = st.sources[static_cast<size_t>(c)];
            const float tg = (src.act.cur <= 0.0f || st.master_gain == 0.0f)
                                 ? 0.0f
                                 : panlaw::distanceGain(src.p[kRho].cur, st.att_db) * src.act.cur * st.master_gain *
                                       st.sub_gain;
            if (!st.sub_gain_valid[static_cast<size_t>(c)]) {
                st.cur_sub_gain[static_cast<size_t>(c)] = tg;
                st.sub_gain_valid[static_cast<size_t>(c)] = 1;
            }
            const float g0 = st.cur_sub_gain[static_cast<size_t>(c)];
            const float g1 = snapEnd ? tg : (g0 + (tg - g0) * frac);
            st.cur_sub_gain[static_cast<size_t>(c)] = g1;
            const t_sample* inC = st.audio_scratch.data() + static_cast<size_t>(c * n);
            if (isSilentBlock(inC, n) || (g0 == 0.0f && g1 == 0.0f)) continue;
            if (g0 == g1) {
                for (int i = 0; i < n; ++i) sub[i] += inC[i] * g0;
            } else {
                const float step = (g1 - g0) * invN;
                float g = g0;
                for (int i = 0; i < n; ++i) {
                    g += step;
                    sub[i] += inC[i] * g;
                }
            }
        }
        st.lowpass.process(sub, n);
        t_sample* subOut = st.out_vecs[static_cast<size_t>(st.sub_channel)];
        for (int i = 0; i < n; ++i) subOut[i] += sub[i];
    }
    if (st.spk_ramp_rem > 0) st.spk_ramp_rem = std::max(0, st.spk_ramp_rem - n);
    return w + 2;
}

void spatPanDsp(SpatPan* x, t_signal** sp) {
    State& st = x->st;
    st.sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
    st.block = std::max(1, sp[0]->s_n);
    st.nin = std::clamp(sp[0]->s_nchans, 1, kMaxSources);
    st.in_audio = sp[0]->s_vec;
    st.audio_scratch.resize(static_cast<size_t>(st.nin * st.block));
    st.sub_buf.resize(static_cast<size_t>(st.block));
    designCrossovers(st, true);
    st.dsp_started = true;

    if (st.hull_dirty && st.use_3d && st.law == Law::Vbap) rebuildHullNow(x);

    const int wanted = std::max(1, st.desired_nout);
    const int nout = st.split_out ? static_cast<int>(st.signal_outlets.size()) : wanted;
    st.dsp_nout = wanted;
    st.out_vecs.resize(static_cast<size_t>(nout));
    if (st.split_out) {
        for (int j = 0; j < nout; ++j) {
            signal_setmultiout(&sp[1 + j], 1);
            st.out_vecs[static_cast<size_t>(j)] = sp[1 + j]->s_vec;
        }
    } else {
        signal_setmultiout(&sp[1], nout);
        for (int j = 0; j < nout; ++j)
            st.out_vecs[static_cast<size_t>(j)] = sp[1]->s_vec + static_cast<size_t>(j * st.block);
    }
    dsp_add(perform, 1, x);
}

// ---------------------------------------------------------------- source messages

void setSourceActive(State& st, int ch, bool on, bool forceImmediate);

void applyParamToChannel(State& st, int param, int ch, float val, float ms, const amb::EaseSpec& spec, bool immediate) {
    if (ch < 0 || ch >= kMaxSources) return;
    SourceState& src = st.sources[static_cast<size_t>(ch)];
    if (src.unlisted) setSourceActive(st, ch, true, immediate);      // a position for it: it sounds again
    if (param == kAzi) val = spk::wrap180(val);
    else if (param == kElev) val = std::clamp(val, -90.0f, 90.0f);
    else if (param == kRho) val = std::max(0.0f, val);
    else if (param == kSpread) val = std::clamp(val, 0.0f, 1.0f);

    const bool snap = immediate || !st.dsp_started || ms <= 0.0f;
    if (snap) {
        src.p[param].setImmediate(val);
    } else {
        if (param == kAzi) {
            const float diff = spk::wrap180(val - src.p[kAzi].cur);
            val = src.p[kAzi].cur + diff;
        }
        src.p[param].startRamp(val, ms, st.sr, spec);
    }
    src.dirty = true;
}

amb::EaseSpec parseEase(const State& st, int argc, const t_atom* argv, int idx) {
    if (idx >= argc) return amb::parseEase(st.default_easing, st.default_p1, st.default_p2);
    const std::string name = atomText(argv[idx]);
    const float p1 = (idx + 1 < argc && argv[idx + 1].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[idx + 1])) : 0.0f;
    const float p2 = (idx + 2 < argc && argv[idx + 2].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[idx + 2])) : 0.0f;
    return amb::parseEase(name, p1, p2);
}

void setSourceActive(State& st, int ch, bool on, bool forceImmediate) {
    const float target = on ? 1.0f : 0.0f;
    const bool immediate = forceImmediate || !st.dsp_started;
    const amb::EaseSpec lin{};
    auto setOne = [&](SourceState& src) {
        if (immediate) src.act.setImmediate(target);
        else src.act.startRamp(target, 20.0f, st.sr, lin);
        src.dirty = true;
        src.unlisted = false;
    };
    if (ch < 0) {
        for (auto& src : st.sources) setOne(src);
    } else if (ch < kMaxSources) {
        setOne(st.sources[static_cast<size_t>(ch)]);
    }
}

// A channel beyond the sources of the scene is silent until the scene or a message gives it one
void muteUnlisted(State& st, size_t listed, bool immediate) {
    if (listed == 0) return;
    for (size_t i = listed; i < st.sources.size(); ++i) {
        SourceState& src = st.sources[i];
        if (src.unlisted || targetVal(src.act) < 0.5f) continue;
        setSourceActive(st, static_cast<int>(i), false, immediate);
        src.unlisted = true;
    }
}

void releaseUnlisted(State& st) {
    for (size_t i = 0; i < st.sources.size(); ++i)
        if (st.sources[i].unlisted) setSourceActive(st, static_cast<int>(i), true, false);
}

void handleParamMsg(SpatPan* x, int param, int argc, const t_atom* argv) {
    State& st = x->st;
    if (argc < 1) return;
    if (argv[0].a_type == A_SYMBOL) {
        const std::string sub = atom_getsymbol(const_cast<t_atom*>(&argv[0]))->s_name;
        if (sub == "all" && argc >= 2 && argv[1].a_type == A_FLOAT) {
            const float val = atom_getfloat(const_cast<t_atom*>(&argv[1]));
            const float ms = (argc >= 3 && argv[2].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[2])) : st.default_line_ms;
            const amb::EaseSpec spec = parseEase(st, argc, argv, 3);
            for (int c = 0; c < kMaxSources; ++c) applyParamToChannel(st, param, c, val, ms, spec, false);
            if (!st.initializing && st.scene) st.scene->publishSources(collectSources(st));
            return;
        }
        if (sub == "stop") {
            if (argc >= 2 && argv[1].a_type == A_FLOAT) {
                const int ch = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[1])));
                if (ch >= 0 && ch < kMaxSources) st.sources[static_cast<size_t>(ch)].p[param].stop();
            } else {
                for (auto& s : st.sources) s.p[param].stop();
            }
            return;
        }
        return;
    }
    if (argc == 1) {
        const float val = atom_getfloat(const_cast<t_atom*>(&argv[0]));
        const amb::EaseSpec spec = amb::parseEase(st.default_easing, st.default_p1, st.default_p2);
        applyParamToChannel(st, param, 0, val, st.default_line_ms, spec, false);
        publishSourceIdx(st, 0, st.default_line_ms);
        return;
    }
    const int ch = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0])));
    if (ch < 0 || ch >= kMaxSources || argv[1].a_type != A_FLOAT) return;
    const float val = atom_getfloat(const_cast<t_atom*>(&argv[1]));
    const float ms = (argc >= 3 && argv[2].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[2])) : st.default_line_ms;
    const amb::EaseSpec spec = parseEase(st, argc, argv, 3);
    applyParamToChannel(st, param, ch, val, ms, spec, false);
    publishSourceIdx(st, ch, ms);
}

void handlePos(SpatPan* x, int argc, const t_atom* argv, bool polar2d, bool immediate) {
    State& st = x->st;
    const int minArgs = polar2d ? 3 : 3;
    if (argc < minArgs || argv[0].a_type != A_FLOAT || argv[1].a_type != A_FLOAT || argv[2].a_type != A_FLOAT) return;
    const int ch = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0])));
    if (ch < 0 || ch >= kMaxSources) {
        pd_error(x, "%s: channel %d out of range (0..%d)", kObj, ch, kMaxSources - 1);
        return;
    }
    const float az = atom_getfloat(const_cast<t_atom*>(&argv[1]));
    const float el = polar2d ? 0.0f : atom_getfloat(const_cast<t_atom*>(&argv[2]));
    const int rhoIdx = polar2d ? 2 : 3;
    const float rho = (argc > rhoIdx && argv[rhoIdx].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[rhoIdx])) : 1.0f;
    const int msIdx = rhoIdx + 1;
    const float ms = (argc > msIdx && argv[msIdx].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[msIdx])) : st.default_line_ms;
    const amb::EaseSpec spec = parseEase(st, argc, argv, msIdx + 1);
    applyParamToChannel(st, kAzi, ch, az, ms, spec, immediate);
    applyParamToChannel(st, kElev, ch, el, ms, spec, immediate);
    applyParamToChannel(st, kRho, ch, rho, ms, spec, immediate);
    publishSourceIdx(st, ch, immediate ? 0.0f : ms);
}

void outputInfo(SpatPan* x) {
    State& st = x->st;
    sendInfo(x, "layout", {sAtom(st.layout_name.c_str())});
    sendInfo(x, "law", {sAtom(lawName(st.law))});
    sendInfo(x, "dim", {sAtom(st.use_3d ? "3d" : "2d")});
    sendInfo(x, "channels", {fAtom(st.desired_nout)});
    sendInfo(x, "speakers", {fAtom(st.real_count)});
    sendInfo(x, "fallback", {fAtom(st.vbap_fallback ? 1 : 0)});
    sendInfo(x, "sub", {st.sub_channel < 0 ? sAtom("off") : fAtom(st.sub_channel)});
    sendInfo(x, "subfreq", {fAtom(st.sub_freq)});
    sendInfo(x, "subgain", {fAtom(st.sub_gain)});
    sendInfo(x, "bass", {fAtom(st.bass_manage ? 1 : 0)});
}

void outputDump(SpatPan* x) {
    outputInfo(x);
    State& st = x->st;
    for (int i = 0; i < st.real_count; ++i) {
        sendInfo(x, "speaker", {fAtom(i), fAtom(st.speakers[static_cast<size_t>(i)].az),
                                fAtom(st.speakers[static_cast<size_t>(i)].el),
                                fAtom(st.speakers[static_cast<size_t>(i)].r),
                                fAtom(st.spk_ch[static_cast<size_t>(i)]),
                                fAtom(st.spk_weight[static_cast<size_t>(i)])});
    }
}

bool setSpeakersFromLayout(SpatPan* x, const std::string& raw, bool immediateHull) {
    State& st = x->st;
    std::string canon;
    std::vector<spk::Speaker> parsed;
    if (!spk::layoutByName(raw, parsed, &canon)) {
        pd_error(x, "%s: unknown layout \"%s\"", kObj, raw.c_str());
        return false;
    }
    st.speakers = std::move(parsed);
    st.layout_name = canon;
    st.route.clear();
    st.fallback_warned = false;
    st.elevated_warned = false;
    rebuildSpeakerCache(x, immediateHull);
    return true;
}

bool handle(SpatPan* x, const std::string& m, int argc, const t_atom* argv) {
    State& st = x->st;
    auto allFloats = [&](int from, int cnt) {
        for (int i = from; i < cnt; ++i)
            if (argv[i].a_type != A_FLOAT) return false;
        return true;
    };

    if (m == "scene") {
        if (st.scene) {
            const std::string before = st.scene->scene_name;
            st.scene->setScene(argc >= 1 ? atomText(argv[0]) : "none", st.canvas, false);
            if (st.scene->scene_name != before) releaseUnlisted(st);
        }
        return true;
    }
    if (m == "pos" || m == "source") {
        handlePos(x, argc, argv, false, false);
        return true;
    }
    if (m == "polar") {
        handlePos(x, argc, argv, true, false);
        return true;
    }
    if (m == "set" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
        const std::string sub = atom_getsymbol(const_cast<t_atom*>(&argv[0]))->s_name;
        if (sub == "pos") { handlePos(x, argc - 1, argv + 1, false, true); return true; }
        if (sub == "polar") { handlePos(x, argc - 1, argv + 1, true, true); return true; }
        if (sub == "active" && argc >= 3) {
            const bool on = atom_getfloat(const_cast<t_atom*>(&argv[2])) != 0.0f;
            if (atomText(argv[1]) == "all") {
                setSourceActive(st, -1, on, true);
                if (!st.initializing && st.scene) st.scene->publishSources(collectSources(st));
            } else if (argv[1].a_type == A_FLOAT) {
                const int ch = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[1])));
                setSourceActive(st, ch, on, true);
                if (!st.initializing && st.scene) st.scene->publishSourceActive(ch, on);
            }
            return true;
        }
        if (sub == "spread" && argc >= 3) {
            const float v = atom_getfloat(const_cast<t_atom*>(&argv[2]));
            if (atomText(argv[1]) == "all") {
                for (int c = 0; c < kMaxSources; ++c) applyParamToChannel(st, kSpread, c, v, 0.0f, {}, true);
                if (!st.initializing && st.scene) st.scene->publishSources(collectSources(st));
            } else if (argv[1].a_type == A_FLOAT) {
                const int ch = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[1])));
                applyParamToChannel(st, kSpread, ch, v, 0.0f, {}, true);
                publishSourceIdx(st, ch, 0.0f);
            }
            return true;
        }
        return handle(x, sub, argc - 1, argv + 1);
    }
    if (m == "azi" || m == "az" || m == "azimuth") { handleParamMsg(x, kAzi, argc, argv); return true; }
    if (m == "elev" || m == "el" || m == "elevation") { handleParamMsg(x, kElev, argc, argv); return true; }
    if (m == "rho" || m == "radius" || m == "distance") { handleParamMsg(x, kRho, argc, argv); return true; }
    if (m == "spread") { handleParamMsg(x, kSpread, argc, argv); return true; }
    if (m == "active" && argc >= 2) {
        const bool on = atom_getfloat(const_cast<t_atom*>(&argv[1])) != 0.0f;
        if (atomText(argv[0]) == "all") {
            setSourceActive(st, -1, on, false);
            if (!st.initializing && st.scene) st.scene->publishSources(collectSources(st));
        } else if (argv[0].a_type == A_FLOAT) {
            const int ch = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0])));
            if (ch < 0 || ch >= kMaxSources) {
                pd_error(x, "%s: channel %d out of range (0..%d)", kObj, ch, kMaxSources - 1);
                return true;
            }
            setSourceActive(st, ch, on, false);
            if (!st.initializing && st.scene) st.scene->publishSourceActive(ch, on);
        }
        return true;
    }
    if (m == "stop") {
        for (auto& s : st.sources) s.stop();
        return true;
    }
    if (m == "reset") {
        for (auto& s : st.sources) s.reset();
        if (!st.initializing && st.scene) st.scene->publishSources(collectSources(st));
        return true;
    }

    // ---- Speakers
    if (m == "layout" && argc >= 1) {
        if (rejectSpkIfEditor(x)) return true;
        if (setSpeakersFromLayout(x, atomText(argv[0]), true)) publishSpeakersToScene(st);
        return true;
    }
    if (m == "ring" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        if (rejectSpkIfEditor(x)) return true;
        const int n = std::clamp(static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0]))), 1, panlaw::kMaxSpeakers);
        const float off = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[1])) : 0.0f;
        const float el = (argc >= 3 && argv[2].a_type == A_FLOAT) ? std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[2])), -90.0f, 90.0f) : 0.0f;
        st.speakers = spk::speakerRing(n, off, el);
        st.layout_name = "custom";
        st.route.clear();
        st.fallback_warned = false;
        st.elevated_warned = false;
        rebuildSpeakerCache(x, true);
        publishSpeakersToScene(st);
        return true;
    }
    if (m == "speakers") {
        if (rejectSpkIfEditor(x)) return true;
        if (argc == 1 && (argv[0].a_type == A_SYMBOL || spk::isNumericLayout(atomText(argv[0])))) {
            if (setSpeakersFromLayout(x, atomText(argv[0]), true)) publishSpeakersToScene(st);
            return true;
        }
        if (argc < 2 || argc % 2 != 0 || !allFloats(0, argc)) {
            pd_error(x, "%s: speakers takes pairs <az el ...>", kObj);
            return true;
        }
        std::vector<spk::Speaker> parsed;
        for (int i = 0; i + 1 < argc && static_cast<int>(parsed.size()) < panlaw::kMaxSpeakers; i += 2) {
            spk::Speaker sp;
            sp.az = spk::wrap180(atom_getfloat(const_cast<t_atom*>(&argv[i])));
            sp.el = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[i + 1])), -90.0f, 90.0f);
            parsed.push_back(sp);
        }
        st.speakers = std::move(parsed);
        st.layout_name = "custom";
        st.route.clear();
        st.fallback_warned = false;
        st.elevated_warned = false;
        rebuildSpeakerCache(x, false);
        publishSpeakersToScene(st);
        return true;
    }
    if (m == "speakers3d") {
        if (rejectSpkIfEditor(x)) return true;
        if (argc < 3 || argc % 3 != 0 || !allFloats(0, argc)) {
            pd_error(x, "%s: speakers3d takes triples <az el r ...>", kObj);
            return true;
        }
        std::vector<spk::Speaker> parsed;
        for (int i = 0; i + 2 < argc && static_cast<int>(parsed.size()) < panlaw::kMaxSpeakers; i += 3) {
            spk::Speaker sp;
            sp.az = spk::wrap180(atom_getfloat(const_cast<t_atom*>(&argv[i])));
            sp.el = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[i + 1])), -90.0f, 90.0f);
            sp.r = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[i + 2])), 0.05f, spk::kMaxRadius);
            parsed.push_back(sp);
        }
        st.speakers = std::move(parsed);
        st.layout_name = "custom";
        st.route.clear();
        st.fallback_warned = false;
        st.elevated_warned = false;
        rebuildSpeakerCache(x, false);
        publishSpeakersToScene(st);
        return true;
    }
    if (m == "speaker" && argc >= 3 && allFloats(0, std::min(argc, 4))) {
        if (rejectSpkIfEditor(x)) return true;
        const int idx = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0])));
        int at = -1, real = 0;
        for (int k = 0; k < static_cast<int>(st.speakers.size()); ++k)
            if (!st.speakers[static_cast<size_t>(k)].imaginary && real++ == idx) at = k;
        if (at < 0 && idx == st.real_count && static_cast<int>(st.speakers.size()) < panlaw::kMaxSpeakers) {
            at = static_cast<int>(st.speakers.size());
            st.speakers.push_back(spk::Speaker{});
        }
        if (at < 0) {
            pd_error(x, "%s: speaker %d out of range", kObj, idx);
            return true;
        }
        auto& sp = st.speakers[static_cast<size_t>(at)];
        sp.az = spk::wrap180(atom_getfloat(const_cast<t_atom*>(&argv[1])));
        sp.el = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[2])), -90.0f, 90.0f);
        if (argc >= 4) sp.r = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[3])), 0.05f, spk::kMaxRadius);
        st.layout_name = "custom";
        st.fallback_warned = false;
        st.elevated_warned = false;
        rebuildSpeakerCache(x, false);
        publishSpeakersToScene(st);
        return true;
    }
    if (m == "imaginary") {
        if (rejectSpkIfEditor(x)) return true;
        if (argc >= 1 && atomText(argv[0]) == "clear") {
            st.speakers.erase(std::remove_if(st.speakers.begin(), st.speakers.end(),
                                             [](const spk::Speaker& s) { return s.imaginary; }),
                              st.speakers.end());
            st.fallback_warned = false;
            rebuildSpeakerCache(x, false);
            publishSpeakersToScene(st);
            return true;
        }
        if (argc >= 2 && allFloats(0, std::min(argc, 3)) && static_cast<int>(st.speakers.size()) < panlaw::kMaxSpeakers) {
            spk::Speaker sp;
            sp.az = spk::wrap180(atom_getfloat(const_cast<t_atom*>(&argv[0])));
            sp.el = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[1])), -90.0f, 90.0f);
            sp.imaginary = true;
            sp.gain = argc >= 3 ? std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[2])), 0.0f, 1.0f) : 1.0f;
            st.speakers.push_back(sp);
            st.fallback_warned = false;
            rebuildSpeakerCache(x, false);
            publishSpeakersToScene(st);
            return true;
        }
        pd_error(x, "%s: imaginary takes clear, or <az> <el> [gain]", kObj);
        return true;
    }
    if (m == "route") {
        if (rejectSpkIfEditor(x)) return true;
        if (argc == 1 && atomText(argv[0]) == "auto") {
            st.route.clear();
        } else {
            if (argc != st.real_count || !allFloats(0, argc)) {
                pd_error(x, "%s: route takes auto or %d channel numbers", kObj, st.real_count);
                return true;
            }
            st.route.resize(static_cast<size_t>(argc));
            for (int i = 0; i < argc; ++i)
                st.route[static_cast<size_t>(i)] = std::clamp(static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[i]))), 0, kMaxOutputs - 1);
        }
        rebuildSpeakerCache(x, true, false);
        publishSpeakersToScene(st);
        return true;
    }
    if (m == "weight" && argc >= 2 && argv[1].a_type == A_FLOAT) {
        const float wv = std::max(0.0f, atom_getfloat(const_cast<t_atom*>(&argv[1])));
        if (atomText(argv[0]) == "all") {
            for (auto& s : st.speakers) if (!s.imaginary) s.weight = wv;
        } else if (argv[0].a_type == A_FLOAT) {
            const int target = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0])));
            int real = 0;
            for (auto& s : st.speakers) {
                if (!s.imaginary && real++ == target) { s.weight = wv; break; }
            }
        }
        rebuildSpeakerCache(x, true, false);
        return true;
    }
    if (m == "weights" && argc >= 1 && allFloats(0, argc)) {
        int wi = 0;
        for (auto& s : st.speakers) {
            if (!s.imaginary && wi < argc)
                s.weight = std::max(0.0f, atom_getfloat(const_cast<t_atom*>(&argv[wi++])));
        }
        rebuildSpeakerCache(x, true, false);
        return true;
    }

    // ---- Params
    if (m == "law" && argc >= 1) {
        Law l = st.law;
        if (!parseLaw(atomText(argv[0]), l)) {
            pd_error(x, "%s: law takes vbap, dbap or pair", kObj);
            return true;
        }
        st.law = l;
        st.fallback_warned = false;
        st.elevated_warned = false;
        rebuildSpeakerCache(x, true, true);
        return true;
    }
    if (m == "dim" && argc >= 1) {
        Dim d = st.dim;
        if (!parseDim(atomText(argv[0]), d)) {
            pd_error(x, "%s: dim takes auto, 2d or 3d", kObj);
            return true;
        }
        st.dim = d;
        st.fallback_warned = false;
        st.elevated_warned = false;
        rebuildSpeakerCache(x, true, true);
        return true;
    }
    if (m == "rolloff" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        st.rolloff_db = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[0])), 0.0f, 48.0f);
        for (auto& s : st.sources) s.dirty = true;
        return true;
    }
    if (m == "blur" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        st.blur = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[0])), 0.0f, 4.0f);
        for (auto& s : st.sources) s.dirty = true;
        return true;
    }
    if (m == "att" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        st.att_db = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[0])), 0.0f, 48.0f);
        for (auto& s : st.sources) s.dirty = true;
        return true;
    }
    if (m == "gain" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        st.master_gain = atom_getfloat(const_cast<t_atom*>(&argv[0]));
        for (auto& s : st.sources) s.dirty = true;
        return true;
    }
    if (m == "ramp" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        st.ramp_ms = std::max(0.0f, atom_getfloat(const_cast<t_atom*>(&argv[0])));
        return true;
    }
    if (m == "linems" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        st.default_line_ms = std::max(0.0f, atom_getfloat(const_cast<t_atom*>(&argv[0])));
        return true;
    }
    if (m == "easing" && argc >= 1) {
        st.default_easing = atomText(argv[0]);
        st.default_p1 = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[1])) : 0.0f;
        st.default_p2 = (argc >= 3 && argv[2].a_type == A_FLOAT) ? atom_getfloat(const_cast<t_atom*>(&argv[2])) : 0.0f;
        return true;
    }
    if (m == "sub") {
        const int prev = st.sub_channel;
        if (argc >= 1 && (atomText(argv[0]) == "off" || atomText(argv[0]) == "none")) {
            st.sub_channel = -1;
        } else if (argc >= 1 && argv[0].a_type == A_FLOAT) {
            const int ch = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[0])));
            if (ch < 0 || ch >= kMaxOutputs) {
                if (ch == -1) st.sub_channel = -1;
                else pd_error(x, "%s: sub <channel|-1|off> [<crossover Hz>]", kObj);
            } else {
                st.sub_channel = ch;
                if (argc > 1 && argv[1].a_type == A_FLOAT)
                    st.sub_freq = std::max(10.0, static_cast<double>(atom_getfloat(const_cast<t_atom*>(&argv[1]))));
            }
        } else {
            pd_error(x, "%s: sub <channel|-1|off> [<crossover Hz>]", kObj);
            return true;
        }
        designCrossovers(st, prev < 0 && st.sub_channel >= 0);
        rebuildSpeakerCache(x, false, true);
        return true;
    }
    if (m == "subfreq") {
        if (argc >= 1 && argv[0].a_type == A_FLOAT) {
            st.sub_freq = std::max(10.0, static_cast<double>(atom_getfloat(const_cast<t_atom*>(&argv[0]))));
            designCrossovers(st, false);
        } else {
            pd_error(x, "%s: subfreq <Hz>", kObj);
        }
        return true;
    }
    if (m == "subgain") {
        if (argc >= 1 && argv[0].a_type == A_FLOAT) {
            const float g = atom_getfloat(const_cast<t_atom*>(&argv[0]));
            st.sub_gain = std::isfinite(g) ? std::max(0.0f, g) : 0.0f;
        } else {
            pd_error(x, "%s: subgain <linear>", kObj);
        }
        return true;
    }
    if (m == "bass") {
        st.bass_manage = argc == 0 || atom_getfloat(const_cast<t_atom*>(&argv[0])) != 0.0f;
        for (auto& f : st.highpass) f.reset();
        return true;
    }
    if (m == "info") { outputInfo(x); return true; }
    if (m == "dump") { outputDump(x); return true; }
    return false;
}

void spatPanAnything(SpatPan* x, t_symbol* s, int argc, t_atom* argv) {
    if (s && !handle(x, s->s_name, argc, argv))
        pd_error(x, "%s: no method for \"%s\"", kObj, s->s_name);
}

void spatPanPreset(SpatPan* x, t_symbol*, int argc, t_atom* argv) {
    if (argc < 2 || argv[0].a_type != A_SYMBOL || argv[1].a_type != A_SYMBOL) return;
    State& st = x->st;
    const std::string what = atom_getsymbol(&argv[0])->s_name;
    t_symbol* receiver = atom_getsymbol(&argv[1]);

    if (what == "key") {
        if (!st.preset_name || !receiver->s_thing) return;
        t_atom a[2];
        SETSYMBOL(&a[0], st.preset_name);
        SETFLOAT(&a[1], 0);
        pd_typedmess(receiver->s_thing, gensym("key"), 2, a);
    } else if (what == "get") {
        auto sendData = [&](const char* sel, std::vector<t_atom> a) {
            a.insert(a.begin(), sAtom(sel));
            if (receiver->s_thing)
                pd_typedmess(receiver->s_thing, gensym("data"), static_cast<int>(a.size()), a.data());
        };
        sendData("law", {sAtom(lawName(st.law))});
        sendData("dim", {sAtom(dimName(st.dim))});
        sendData("rolloff", {fAtom(st.rolloff_db)});
        sendData("blur", {fAtom(st.blur)});
        sendData("att", {fAtom(st.att_db)});
        sendData("gain", {fAtom(st.master_gain)});
        sendData("ramp", {fAtom(st.ramp_ms)});
        sendData("linems", {fAtom(st.default_line_ms)});
        sendData("sub", {st.sub_channel < 0 ? sAtom("off") : fAtom(st.sub_channel)});
        sendData("subfreq", {fAtom(st.sub_freq)});
        sendData("subgain", {fAtom(st.sub_gain)});
        sendData("bass", {fAtom(st.bass_manage ? 1 : 0)});

        if (!st.scene || !st.scene->active()) {
            if (st.layout_name != "custom") {
                sendData("layout", {sAtom(st.layout_name.c_str())});
            } else {
                std::vector<t_atom> sp;
                for (const auto& s : st.speakers)
                    if (!s.imaginary) { sp.push_back(fAtom(s.az)); sp.push_back(fAtom(s.el)); sp.push_back(fAtom(s.r)); }
                if (!sp.empty()) sendData("speakers3d", sp);
            }
            sendData("imaginary", {sAtom("clear")});
            for (const auto& s : st.speakers)
                if (s.imaginary) sendData("imaginary", {fAtom(s.az), fAtom(s.el), fAtom(s.gain)});
            if (!st.route.empty()) {
                std::vector<t_atom> rt;
                for (int c : st.route) rt.push_back(fAtom(c));
                sendData("route", rt);
            }
            std::vector<t_atom> ws;
            bool anyWeight = false;
            for (const auto& s : st.speakers) {
                if (!s.imaginary) {
                    ws.push_back(fAtom(s.weight));
                    if (std::abs(s.weight - 1.0f) > 1e-4f) anyWeight = true;
                }
            }
            if (anyWeight) sendData("weights", ws);

            sendData("reset", {});
            for (int c = 0; c < kMaxSources; ++c) {
                const auto& s = st.sources[static_cast<size_t>(c)];
                if (s.isDefault()) continue;
                sendData("pos", {fAtom(c), fAtom(s.p[kAzi].cur), fAtom(s.p[kElev].cur), fAtom(s.p[kRho].cur), fAtom(0.0f)});
                if (s.p[kSpread].cur != 0.0f) sendData("spread", {fAtom(c), fAtom(s.p[kSpread].cur), fAtom(0.0f)});
                if (s.act.cur < 0.5f) sendData("active", {fAtom(c), fAtom(0)});
            }
        }
    } else if (what == "set") {
        spatPanAnything(x, atom_getsymbol(&argv[1]), argc - 2, argv + 2);
    }
}

bool isKey(const t_atom& a) { return a.a_type == A_SYMBOL && a.a_w.w_symbol->s_name[0] == '@'; }

void parseArgs(SpatPan* x, int argc, const t_atom* argv) {
    State& st = x->st;
    setSpeakersFromLayout(x, "quad", true);
    int i = 0;
    for (; i < argc && !isKey(argv[i]); ++i) {
        const std::string w = atomText(argv[i]);
        Law parsedLaw;
        if (parseLaw(w, parsedLaw)) {
            st.law = parsedLaw;
        } else if (argv[i].a_type == A_FLOAT && !spk::isNumericLayout(w)) {
            const int n = std::clamp(static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[i]))), 1, panlaw::kMaxSpeakers);
            const float off = (n % 2 == 0) ? 180.0f / static_cast<float>(n) : 0.0f;
            st.speakers = spk::speakerRing(n, off, 0.0f);
            st.layout_name = "custom";
            st.route.clear();
            st.spk_explicit = true;
        } else {
            setSpeakersFromLayout(x, w, true);
            st.spk_explicit = true;
        }
    }

    std::string preset;
    for (int pass = 0; pass < 2; ++pass) {
        for (int j = i; j < argc;) {
            const std::string key = atomText(argv[j]).substr(1);
            const int first = ++j;
            while (j < argc && !isKey(argv[j])) ++j;
            const int n = j - first;
            const bool isSpk = key == "layout" || key == "ring" || key == "speakers" || key == "speakers3d";
            if (isSpk != (pass == 0)) continue;
            if (key == "split") {
                st.split_out = n == 0 || atom_getfloat(const_cast<t_atom*>(&argv[first])) != 0.0f;
            } else if (key == "scene") {
                if (n > 0) st.initial_scene = atomText(argv[first]);
            } else if (key == "presetname") {
                for (int k = first; k < j; ++k) preset += (preset.empty() ? "" : " ") + atomText(argv[k]);
            } else if (key == "weight") {
                handle(x, "weights", n, argv + first);
            } else if (key == "info" || key == "dump" || !handle(x, key, n, argv + first)) {
                pd_error(x, "%s: unknown attribute @%s", kObj, key.c_str());
            } else if (isSpk || key == "imaginary" || key == "route") {
                st.spk_explicit = true;
            }
        }
    }
    if (!preset.empty()) st.preset_name = gensym(preset.c_str());
    rebuildSpeakerCache(x, true, false);
}

void initScene(SpatPan* x) {
    State& st = x->st;
    gramsci::scene::Callbacks cb;
    cb.getSpeakersPrio = [x]() -> int {
        return x->st.spk_explicit ? gramsci::scene::PrioExplicit : gramsci::scene::PrioNone;
    };
    cb.getSourcesPrio = []() -> int { return gramsci::scene::PrioNone; };
    cb.getSpeakers = [x](std::vector<spk::Speaker>& out, float& unit, int& subCh) {
        unit = 1.0f;
        subCh = x->st.sub_channel;
        out = speakersWithRoute(x->st);
    };
    cb.onSpkFull = [x](const std::vector<spk::Speaker>& list, float, int subCh) {
        x->st.scene_spk = list;
        if (subCh >= 0 && subCh < kMaxOutputs) {
            const bool turnedOn = x->st.sub_channel < 0;
            x->st.sub_channel = subCh;
            designCrossovers(x->st, turnedOn);
        }
        applySceneSpeakers(x);
    };
    cb.onSpkOne = [x](int idx, const spk::Speaker& s) {
        if (idx < 0 || idx >= static_cast<int>(x->st.scene_spk.size())) return;
        x->st.scene_spk[static_cast<size_t>(idx)] = s;
        applySceneSpeakers(x);
    };
    cb.onSrcFull = [x](const std::vector<spk::Source>& list) {
        State& st = x->st;
        const size_t n = std::min(list.size(), static_cast<size_t>(kMaxSources));
        const amb::EaseSpec spec = amb::parseEase(st.default_easing, st.default_p1, st.default_p2);
        const bool snap = !st.dsp_started;
        for (size_t i = 0; i < n; ++i) {
            const int ch = static_cast<int>(i);
            applyParamToChannel(st, kAzi, ch, list[i].az, st.default_line_ms, spec, snap);
            applyParamToChannel(st, kElev, ch, list[i].el, st.default_line_ms, spec, snap);
            applyParamToChannel(st, kRho, ch, list[i].r, st.default_line_ms, spec, snap);
            applyParamToChannel(st, kSpread, ch, list[i].spread, st.default_line_ms, spec, snap);
            setSourceActive(st, ch, list[i].active, snap);
        }
        muteUnlisted(st, n, snap);
    };
    cb.onSrcOne = [x](int idx, float az, float el, float r, float spread, bool active, float ms,
                       const std::string& curve) {
        if (idx < 0 || idx >= kMaxSources) return;
        State& st = x->st;
        const float lineMs = ms > 0.0f ? ms : st.default_line_ms;
        const amb::EaseSpec spec = amb::parseEase(curve, st.default_p1, st.default_p2);
        applyParamToChannel(st, kAzi, idx, az, lineMs, spec, false);
        applyParamToChannel(st, kElev, idx, el, lineMs, spec, false);
        applyParamToChannel(st, kRho, idx, r, lineMs, spec, false);
        applyParamToChannel(st, kSpread, idx, spread, lineMs, spec, false);
        if ((st.sources[static_cast<size_t>(idx)].act.cur >= 0.5f) != active) setSourceActive(st, idx, active, false);
    };
    cb.onSrcActive = [x](int idx, bool active) {
        if (idx >= 0 && idx < kMaxSources) setSourceActive(x->st, idx, active, false);
    };
    st.scene = new gramsci::scene::Client();
    st.scene->init(gramsci::scene::Role::Pan, std::move(cb));
    if (!st.initial_scene.empty()) st.scene->setScene(st.initial_scene, st.canvas, false);
}

void* spatPanNew(t_symbol*, int argc, t_atom* argv) {
    SpatPan* x = reinterpret_cast<SpatPan*>(pd_new(spat_pan_class));
    x->dummy_f = 0.0f;
    new (&x->st) State();
    x->st.canvas = canvas_getcurrent();
    x->st.sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
    x->st.hull_clock = clock_new(x, reinterpret_cast<t_method>(onHullClock));
    amb::tables();
    parseArgs(x, argc, argv);
    initScene(x);
    x->st.initializing = false;

    const int nOut = x->st.split_out ? x->st.desired_nout : 1;
    for (int j = 0; j < nOut; ++j) x->st.signal_outlets.push_back(outlet_new(&x->obj, &s_signal));
    x->st.info = outlet_new(&x->obj, nullptr);
    x->st.link_sync.start(&x->obj, x->st.canvas, nOut, x->st.info, x->st.scene);
    return x;
}

void spatPanFree(SpatPan* x) {
    x->st.link_sync.stop();
    delete x->st.scene;
    x->st.scene = nullptr;
    if (x->st.hull_clock) clock_free(x->st.hull_clock);
    x->st.~State();
}

}  // namespace

extern "C" void setup_gr0x2espat0x2epan_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    spat_pan_class = class_new(gensym(kObj),
                               reinterpret_cast<t_newmethod>(reinterpret_cast<void*>(spatPanNew)),
                               reinterpret_cast<t_method>(spatPanFree), sizeof(SpatPan),
                               CLASS_DEFAULT | CLASS_MULTICHANNEL, A_GIMME, 0);
    CLASS_MAINSIGNALIN(spat_pan_class, SpatPan, dummy_f);
    class_addmethod(spat_pan_class, reinterpret_cast<t_method>(spatPanDsp), gensym("dsp"), A_CANT, 0);
    class_addanything(spat_pan_class, reinterpret_cast<t_method>(spatPanAnything));
    class_addmethod(spat_pan_class, reinterpret_cast<t_method>(spatPanPreset), gensym("gr-preset"), A_GIMME, 0);
    class_sethelpsymbol(spat_pan_class, gensym(kObj));
}

extern "C" void setup_gr0x2espat0x2epan0x7e(void) {
    setup_gr0x2espat0x2epan_tilde();
}
