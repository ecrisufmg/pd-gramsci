/**
 * @file amb_enc_tilde.cpp
 * @brief gr.spat.amb.enc~ (alias gr.amb.enc~) - multichannel Higher-Order Ambisonics encoder (ACN, orders 0..8)
 *
 * Encodes one or more input audio channels (mono, stereo or any multichannel snake~) into a
 * single multichannel Ambisonics bus in ACN channel order, summing the spatialized fields of
 * all input channels.
 *
 * Modes:
 *   - Control mode (default): 1 multichannel signal inlet + 3 control inlets (azi, elev, rho).
 *     A plain float on inlets 1..3 addresses channel 0; lists take a 0-based channel index:
 *       [<ch> <val>(  or  [<ch> <val> <time_ms> [<easing> [<p1> [<p2>]]]](
 *   - Signal mode (@sig): 4 multichannel signal inlets (audio~, azi~, elev~, rho~), modulated at
 *     audio rate. A 1-channel parameter signal (or unconnected inlet) applies to all audio channels.
 *
 * Attributes: @ord <0..8> (default 1), @norm <sn3d|n3d|maxn> (default sn3d), @sig [0|1],
 *             @dist [0|1] (default 1), @rolloff <dB> (default 6), @gain <lin> (default 1),
 *             @linems <ms> (default 0), @easing <name> (default linear), @split [0|1],
 *             @presetname <name>.
 */

#include "m_pd.h"
#include "gr_amb.h"
#include "gr_ramp.h"
#include "gr_scene.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

namespace amb = gramsci::amb;

constexpr int kMaxSources = 1024;

enum ParamIdx { kAzi = 0, kElev = 1, kRho = 2, kSpread = 3 };

using gramsci::ParamRamp;

struct SourceState {
    ParamRamp p[4];
    ParamRamp act;
    bool dirty = true;
    bool unlisted = false;   // muted because the scene has no source for this channel

    SourceState() {
        p[kAzi].setImmediate(0.0f);
        p[kElev].setImmediate(0.0f);
        p[kRho].setImmediate(1.0f);
        p[kSpread].setImmediate(0.0f);
        act.setImmediate(1.0f);
    }

    bool isDefault() const {
        return !p[0].active && !p[1].active && !p[2].active && !p[3].active && !act.active &&
               p[kAzi].cur == 0.0f && p[kElev].cur == 0.0f && p[kRho].cur == 1.0f &&
               p[kSpread].cur == 0.0f && act.cur == 1.0f;
    }
};

struct AmbEnc;

struct ProxyInlet {
    t_pd pd;
    AmbEnc* owner;
    int param;   // 0 = azi, 1 = elev, 2 = rho
};

t_class* amb_enc_class = nullptr;
t_class* proxy_class = nullptr;

struct State {
    int order = 1;
    amb::Norm norm = amb::Norm::SN3D;
    bool sig_mode = false;
    bool split_out = false;
    bool use_dist = true;
    float rolloff_db = 6.0f;
    float master_gain = 1.0f;
    float default_line_ms = 0.0f;
    std::string default_easing = "linear";
    float default_p1 = 0.0f;
    float default_p2 = 0.0f;
    t_symbol* preset_name = nullptr;

    double sr = 48000.0;
    int block = 64;
    bool dsp_started = false;
    int nin = 1;
    int naz = 1;
    int nel = 1;
    int nrho = 1;
    int dsp_nout = 0;

    t_sample* in_audio = nullptr;
    t_sample* in_azi = nullptr;
    t_sample* in_elev = nullptr;
    t_sample* in_rho = nullptr;
    std::vector<t_sample*> out_vecs;

    std::vector<t_sample> audio_scratch;
    std::vector<t_sample> azi_scratch;
    std::vector<t_sample> elev_scratch;
    std::vector<t_sample> rho_scratch;

    std::array<SourceState, kMaxSources> sources{};
    std::vector<std::array<float, amb::kMaxChannels>> sh_prev;
    std::vector<uint8_t> sh_valid;

    std::vector<ProxyInlet*> proxies;
    std::vector<t_outlet*> outlets;

    t_canvas* canvas = nullptr;
    std::string initial_scene;
    gramsci::scene::Client* scene = nullptr;
};

struct AmbEnc {
    t_object obj;
    t_float dummy_f;
    State st;
};

// ---------------------------------------------------------------- helpers

std::string atomToString(const t_atom& a) {
    if (a.a_type == A_SYMBOL && a.a_w.w_symbol) return a.a_w.w_symbol->s_name;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%g", static_cast<double>(atom_getfloat(&a)));
    return buf;
}

float sanitizeParam(int param, float v) {
    if (!std::isfinite(v)) return param == kRho ? 1.0f : 0.0f;
    if (param == kRho && v < 0.0f) return 0.0f;
    if (param == kSpread) return std::clamp(v, 0.0f, 1.0f);
    return v;
}

void markAllDirty(State& st) {
    for (auto& s : st.sources) s.dirty = true;
}

float targetVal(const ParamRamp& r) { return r.active ? r.target : r.cur; }

std::vector<gramsci::spk::Source> collectSources(const State& st) {
    const int n = std::clamp(st.nin, 1, kMaxSources);
    std::vector<gramsci::spk::Source> out(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        const auto& s = st.sources[static_cast<size_t>(i)];
        out[static_cast<size_t>(i)].az = gramsci::spk::wrap180(targetVal(s.p[kAzi]));
        out[static_cast<size_t>(i)].el = targetVal(s.p[kElev]);
        out[static_cast<size_t>(i)].r = targetVal(s.p[kRho]);
        out[static_cast<size_t>(i)].spread = targetVal(s.p[kSpread]);
        out[static_cast<size_t>(i)].active = targetVal(s.act) >= 0.5f;
    }
    return out;
}

void publishSourceIdx(State& st, int ch, float ms = 0.0f) {
    if (!st.scene || ch < 0 || ch >= kMaxSources) return;
    const auto& s = st.sources[static_cast<size_t>(ch)];
    st.scene->publishSourceOne(ch, gramsci::spk::wrap180(targetVal(s.p[kAzi])), targetVal(s.p[kElev]),
                               targetVal(s.p[kRho]), targetVal(s.p[kSpread]), targetVal(s.act) >= 0.5f, ms,
                               st.default_easing.c_str());
}

void startChannelRamp(SourceState& src, int param, float val, float timeMs, double sr, const amb::EaseSpec& spec,
                      bool immediate) {
    val = sanitizeParam(param, val);
    if (immediate || !(timeMs > 0.0f)) {
        src.p[param].setImmediate(val);
    } else {
        if (param == kAzi) {
            const float diff = val - src.p[kAzi].cur;
            if (std::fabs(diff) > 180.0f && std::fabs(diff) < 360.0f) {
                src.p[kAzi].cur += (diff > 0.0f) ? 360.0f : -360.0f;
            }
        }
        src.p[param].startRamp(val, timeMs, sr, spec);
    }
    src.dirty = true;
}

void applyActive(State& st, int ch, bool on);

void applyParamToChannel(State& st, int param, int ch, float val, float timeMs, const amb::EaseSpec& spec, bool immediate) {
    if (ch < 0 || ch >= kMaxSources) return;
    if (st.sources[static_cast<size_t>(ch)].unlisted) applyActive(st, ch, true);     // a position for it: it sounds again
    startChannelRamp(st.sources[static_cast<size_t>(ch)], param, val, timeMs, st.sr, spec, immediate);
}

void applyParamToAll(State& st, int param, float val, float timeMs, const amb::EaseSpec& spec, bool immediate) {
    for (int ch = 0; ch < kMaxSources; ++ch) {
        startChannelRamp(st.sources[static_cast<size_t>(ch)], param, val, timeMs, st.sr, spec, immediate);
    }
}

void applyActive(State& st, int ch, bool on) {
    const float target = on ? 1.0f : 0.0f;
    const bool immediate = !st.dsp_started;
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

void evalWithSpreadAndActive(const State& st, float az, float el, float rho, float spread, float active, float* coeffs) {
    const int nout = amb::channelsForOrder(st.order);
    if (active <= 0.0f) {
        std::memset(coeffs, 0, static_cast<size_t>(nout) * sizeof(float));
        return;
    }
    amb::evalSourceCoeffs(st.order, st.norm, st.use_dist, st.rolloff_db, st.master_gain, az, el, rho, coeffs);
    const float s = std::clamp(spread, 0.0f, 1.0f);
    if (s > 0.0f && st.order > 0) {
        float w[amb::kMaxOrder + 1];
        w[0] = 1.0f;
        const float k = 1.0f - s;
        for (int l = 1; l <= st.order; ++l) w[l] = w[l - 1] * k;
        float e_before = 0.0f, e_after = 0.0f;
        for (int j = 0; j < nout; ++j) {
            e_before += coeffs[j] * coeffs[j];
            coeffs[j] *= w[amb::isqrtInt(j)];
            e_after += coeffs[j] * coeffs[j];
        }
        const float scale = (e_after > 1e-12f ? std::sqrt(e_before / e_after) : 1.0f) * active;
        for (int j = 0; j < nout; ++j) coeffs[j] *= scale;
    } else if (active != 1.0f) {
        for (int j = 0; j < nout; ++j) coeffs[j] *= active;
    }
}

// A channel beyond the sources of the scene is silent until the scene or a message gives it one
void muteUnlisted(State& st, size_t listed) {
    if (listed == 0) return;
    for (size_t i = listed; i < st.sources.size(); ++i) {
        SourceState& src = st.sources[i];
        if (src.unlisted || (src.act.active ? src.act.target : src.act.cur) < 0.5f) continue;
        applyActive(st, static_cast<int>(i), false);
        src.unlisted = true;
    }
}

void releaseUnlisted(State& st) {
    for (size_t i = 0; i < st.sources.size(); ++i)
        if (st.sources[i].unlisted) applyActive(st, static_cast<int>(i), true);
}

amb::EaseSpec parseOptionalEase(const State& st, int argc, const t_atom* argv, int easeIdx) {
    if (easeIdx >= argc) return amb::parseEase(st.default_easing, st.default_p1, st.default_p2);
    const std::string name = atomToString(argv[easeIdx]);
    const float p1 = (easeIdx + 1 < argc && argv[easeIdx + 1].a_type == A_FLOAT) ? atom_getfloat(&argv[easeIdx + 1]) : 0.0f;
    const float p2 = (easeIdx + 2 < argc && argv[easeIdx + 2].a_type == A_FLOAT) ? atom_getfloat(&argv[easeIdx + 2]) : 0.0f;
    return amb::parseEase(name, p1, p2);
}

// Handles messages targeting a single parameter (from proxy inlets 1..3 or selectors azi/elev/rho on inlet 0)
void handleParamMessage(AmbEnc* x, int param, int argc, const t_atom* argv) {
    State& st = x->st;
    if (argc < 1) return;

    if (argv[0].a_type == A_SYMBOL) {
        const std::string sub = atom_getsymbol(&argv[0])->s_name;
        if (sub == "set") {
            if (argc == 2 && argv[1].a_type == A_FLOAT) {
                applyParamToChannel(st, param, 0, atom_getfloat(&argv[1]), 0.0f, {}, true);
                publishSourceIdx(st, 0, 0.0f);
            } else if (argc >= 3 && argv[1].a_type == A_SYMBOL &&
                       (!std::strcmp(atom_getsymbol(&argv[1])->s_name, "all") ||
                        !std::strcmp(atom_getsymbol(&argv[1])->s_name, "*")) &&
                       argv[2].a_type == A_FLOAT) {
                applyParamToAll(st, param, atom_getfloat(&argv[2]), 0.0f, {}, true);
                if (st.scene) st.scene->publishSources(collectSources(st));
            } else if (argc >= 3 && argv[1].a_type == A_FLOAT && argv[2].a_type == A_FLOAT) {
                const int ch = static_cast<int>(atom_getfloat(&argv[1]));
                if (ch < 0 || ch >= kMaxSources) {
                    pd_error(x, "gr.amb.enc~: channel %d out of range (0..%d)", ch, kMaxSources - 1);
                    return;
                }
                applyParamToChannel(st, param, ch, atom_getfloat(&argv[2]), 0.0f, {}, true);
                publishSourceIdx(st, ch, 0.0f);
            }
            return;
        }
        if (sub == "all" || sub == "*") {
            if (argc < 2 || argv[1].a_type != A_FLOAT) return;
            const float val = atom_getfloat(&argv[1]);
            const float ms = (argc >= 3 && argv[2].a_type == A_FLOAT) ? atom_getfloat(&argv[2]) : st.default_line_ms;
            const amb::EaseSpec spec = parseOptionalEase(st, argc, argv, 3);
            applyParamToAll(st, param, val, ms, spec, false);
            if (st.scene) st.scene->publishSources(collectSources(st));
            return;
        }
        if (sub == "stop") {
            if (argc >= 2 && argv[1].a_type == A_FLOAT) {
                const int ch = static_cast<int>(atom_getfloat(&argv[1]));
                if (ch >= 0 && ch < kMaxSources) st.sources[static_cast<size_t>(ch)].p[param].stop();
            } else {
                for (auto& s : st.sources) s.p[param].stop();
            }
            return;
        }
        pd_error(x, "gr.amb.enc~: invalid parameter argument \"%s\"", sub.c_str());
        return;
    }

    // Numeric forms:
    //   1 float:  <val> -> channel 0
    //   2+ atoms: <ch> <val> [<time_ms> [<easing> [<p1> [<p2>]]]]
    if (argc == 1) {
        const float val = atom_getfloat(&argv[0]);
        const amb::EaseSpec spec = amb::parseEase(st.default_easing, st.default_p1, st.default_p2);
        applyParamToChannel(st, param, 0, val, st.default_line_ms, spec, false);
        publishSourceIdx(st, 0, st.default_line_ms);
        return;
    }

    const int ch = static_cast<int>(atom_getfloat(&argv[0]));
    if (ch < 0 || ch >= kMaxSources) {
        pd_error(x, "gr.amb.enc~: channel %d out of range (0..%d)", ch, kMaxSources - 1);
        return;
    }
    if (argv[1].a_type != A_FLOAT) return;
    const float val = atom_getfloat(&argv[1]);
    const float ms = (argc >= 3 && argv[2].a_type == A_FLOAT) ? atom_getfloat(&argv[2]) : st.default_line_ms;
    const amb::EaseSpec spec = parseOptionalEase(st, argc, argv, 3);
    applyParamToChannel(st, param, ch, val, ms, spec, false);
    publishSourceIdx(st, ch, ms);
}

// ---------------------------------------------------------------- proxy inlet callbacks

void proxyFloat(ProxyInlet* p, t_floatarg f) {
    t_atom a;
    SETFLOAT(&a, f);
    handleParamMessage(p->owner, p->param, 1, &a);
}

void proxyList(ProxyInlet* p, t_symbol*, int argc, t_atom* argv) {
    handleParamMessage(p->owner, p->param, argc, argv);
}

void proxyAnything(ProxyInlet* p, t_symbol* s, int argc, t_atom* argv) {
    std::vector<t_atom> buf(static_cast<size_t>(argc + 1));
    SETSYMBOL(&buf[0], s);
    for (int i = 0; i < argc; ++i) buf[static_cast<size_t>(i + 1)] = argv[i];
    handleParamMessage(p->owner, p->param, argc + 1, buf.data());
}

// ---------------------------------------------------------------- DSP

bool isSilentBlock(const t_sample* v, int n) {
    for (int i = 0; i < n; ++i) {
        if (v[i] != 0) return false;
    }
    return true;
}

bool isConstantBlock(const t_sample* v, int n) {
    const t_sample v0 = v[0];
    for (int i = 1; i < n; ++i) {
        if (v[i] != v0) return false;
    }
    return true;
}

t_int* performControl(t_int* w) {
    AmbEnc* x = reinterpret_cast<AmbEnc*>(w[1]);
    State& st = x->st;
    const int n = st.block;
    const int nin = st.nin;
    const int nout = amb::channelsForOrder(st.order);
    if (nout != st.dsp_nout) return w + 2;

    std::memcpy(st.audio_scratch.data(), st.in_audio, static_cast<size_t>(nin * n) * sizeof(t_sample));
    for (int j = 0; j < nout; ++j) {
        std::memset(st.out_vecs[static_cast<size_t>(j)], 0, static_cast<size_t>(n) * sizeof(t_sample));
    }

    const float inv_n = 1.0f / static_cast<float>(n);
    float sh_curr[amb::kMaxChannels];

    for (int c = 0; c < nin; ++c) {
        SourceState& src = st.sources[static_cast<size_t>(c)];
        float* sh0 = st.sh_prev[static_cast<size_t>(c)].data();
        const bool stepped_az = src.p[kAzi].step(n);
        const bool stepped_el = src.p[kElev].step(n);
        const bool stepped_rh = src.p[kRho].step(n);
        const bool stepped_sp = src.p[kSpread].step(n);
        const bool stepped_ac = src.act.step(n);
        const bool changed = src.dirty || stepped_az || stepped_el || stepped_rh || stepped_sp || stepped_ac ||
                             !st.sh_valid[static_cast<size_t>(c)];

        const t_sample* in_c = st.audio_scratch.data() + static_cast<size_t>(c * n);
        const bool silent = isSilentBlock(in_c, n);

        if (!changed) {
            if (silent) continue;
            for (int j = 0; j < nout; ++j) {
                const float g = sh0[j];
                if (g == 0.0f) continue;
                t_sample* out_j = st.out_vecs[static_cast<size_t>(j)];
                for (int i = 0; i < n; ++i) out_j[i] += in_c[i] * g;
            }
            continue;
        }

        evalWithSpreadAndActive(st, src.p[kAzi].cur, src.p[kElev].cur, src.p[kRho].cur,
                                src.p[kSpread].cur, src.act.cur, sh_curr);
        src.dirty = false;

        if (!st.sh_valid[static_cast<size_t>(c)]) {
            std::memcpy(sh0, sh_curr, static_cast<size_t>(nout) * sizeof(float));
            st.sh_valid[static_cast<size_t>(c)] = 1;
            if (!silent) {
                for (int j = 0; j < nout; ++j) {
                    const float g = sh0[j];
                    if (g == 0.0f) continue;
                    t_sample* out_j = st.out_vecs[static_cast<size_t>(j)];
                    for (int i = 0; i < n; ++i) out_j[i] += in_c[i] * g;
                }
            }
            continue;
        }

        if (!silent) {
            for (int j = 0; j < nout; ++j) {
                const float g0 = sh0[j];
                const float g1 = sh_curr[j];
                if (g0 == 0.0f && g1 == 0.0f) continue;
                t_sample* out_j = st.out_vecs[static_cast<size_t>(j)];
                if (g0 == g1) {
                    for (int i = 0; i < n; ++i) out_j[i] += in_c[i] * g0;
                } else {
                    const float step = (g1 - g0) * inv_n;
                    float g = g0;
                    for (int i = 0; i < n; ++i) {
                        out_j[i] += in_c[i] * g;
                        g += step;
                    }
                }
            }
        }
        std::memcpy(sh0, sh_curr, static_cast<size_t>(nout) * sizeof(float));
    }

    return w + 2;
}

t_int* performSignal(t_int* w) {
    AmbEnc* x = reinterpret_cast<AmbEnc*>(w[1]);
    State& st = x->st;
    const int n = st.block;
    const int nin = st.nin;
    const int nout = amb::channelsForOrder(st.order);
    if (nout != st.dsp_nout) return w + 2;

    std::memcpy(st.audio_scratch.data(), st.in_audio, static_cast<size_t>(nin * n) * sizeof(t_sample));
    std::memcpy(st.azi_scratch.data(), st.in_azi, static_cast<size_t>(st.naz * n) * sizeof(t_sample));
    std::memcpy(st.elev_scratch.data(), st.in_elev, static_cast<size_t>(st.nel * n) * sizeof(t_sample));
    std::memcpy(st.rho_scratch.data(), st.in_rho, static_cast<size_t>(st.nrho * n) * sizeof(t_sample));

    for (int j = 0; j < nout; ++j) {
        std::memset(st.out_vecs[static_cast<size_t>(j)], 0, static_cast<size_t>(n) * sizeof(t_sample));
    }

    float sh[amb::kMaxChannels];

    for (int c = 0; c < nin; ++c) {
        SourceState& src = st.sources[static_cast<size_t>(c)];
        const float act0 = src.act.cur;
        const float spr0 = src.p[kSpread].cur;
        const bool stepped_ac = src.act.step(n);
        const bool stepped_sp = src.p[kSpread].step(n);
        const float act1 = src.act.cur;
        const float spr1 = src.p[kSpread].cur;

        const t_sample* in_c = st.audio_scratch.data() + static_cast<size_t>(c * n);
        if (isSilentBlock(in_c, n) || (act0 <= 0.0f && act1 <= 0.0f)) continue;

        const t_sample* az_c = (st.naz == 1) ? st.azi_scratch.data()
                                             : (c < st.naz ? st.azi_scratch.data() + static_cast<size_t>(c * n) : nullptr);
        const t_sample* el_c = (st.nel == 1) ? st.elev_scratch.data()
                                             : (c < st.nel ? st.elev_scratch.data() + static_cast<size_t>(c * n) : nullptr);
        const t_sample* rh_c = (st.nrho == 1) ? st.rho_scratch.data()
                                              : (c < st.nrho ? st.rho_scratch.data() + static_cast<size_t>(c * n) : nullptr);

        const bool const_az = !az_c || isConstantBlock(az_c, n);
        const bool const_el = !el_c || isConstantBlock(el_c, n);
        const bool const_rh = !rh_c || isConstantBlock(rh_c, n);

        if (const_az && const_el && const_rh && !stepped_ac && !stepped_sp) {
            const float az = az_c ? static_cast<float>(az_c[0]) : 0.0f;
            const float el = el_c ? static_cast<float>(el_c[0]) : 0.0f;
            const float rh = rh_c ? static_cast<float>(rh_c[0]) : 1.0f;
            evalWithSpreadAndActive(st, az, el, rh, spr1, act1, sh);
            for (int j = 0; j < nout; ++j) {
                const float g = sh[j];
                if (g == 0.0f) continue;
                t_sample* out_j = st.out_vecs[static_cast<size_t>(j)];
                for (int i = 0; i < n; ++i) out_j[i] += in_c[i] * g;
            }
        } else {
            const float inv_n = 1.0f / static_cast<float>(n);
            for (int i = 0; i < n; ++i) {
                const t_sample s = in_c[i];
                if (s == 0) continue;
                const float frac = static_cast<float>(i + 1) * inv_n;
                const float act = stepped_ac ? (act0 + (act1 - act0) * frac) : act1;
                const float spr = stepped_sp ? (spr0 + (spr1 - spr0) * frac) : spr1;
                const float az = az_c ? static_cast<float>(az_c[i]) : 0.0f;
                const float el = el_c ? static_cast<float>(el_c[i]) : 0.0f;
                const float rh = rh_c ? static_cast<float>(rh_c[i]) : 1.0f;
                evalWithSpreadAndActive(st, az, el, rh, spr, act, sh);
                for (int j = 0; j < nout; ++j) {
                    st.out_vecs[static_cast<size_t>(j)][i] += s * sh[j];
                }
            }
        }
    }

    return w + 2;
}

void ambEncDsp(AmbEnc* x, t_signal** sp) {
    State& st = x->st;
    st.sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
    st.block = std::max(1, sp[0]->s_n);
    st.dsp_started = true;
    st.nin = std::clamp(sp[0]->s_nchans, 1, kMaxSources);
    st.in_audio = sp[0]->s_vec;
    st.audio_scratch.resize(static_cast<size_t>(st.nin * st.block));

    int out_base = 1;
    if (st.sig_mode) {
        st.naz = std::clamp(sp[1]->s_nchans, 1, kMaxSources);
        st.nel = std::clamp(sp[2]->s_nchans, 1, kMaxSources);
        st.nrho = std::clamp(sp[3]->s_nchans, 1, kMaxSources);
        st.in_azi = sp[1]->s_vec;
        st.in_elev = sp[2]->s_vec;
        st.in_rho = sp[3]->s_vec;
        st.azi_scratch.resize(static_cast<size_t>(st.naz * st.block));
        st.elev_scratch.resize(static_cast<size_t>(st.nel * st.block));
        st.rho_scratch.resize(static_cast<size_t>(st.nrho * st.block));
        out_base = 4;
    } else {
        st.sh_prev.resize(static_cast<size_t>(st.nin));
        st.sh_valid.assign(static_cast<size_t>(st.nin), 0);
    }

    const int nout = amb::channelsForOrder(st.order);
    st.dsp_nout = nout;
    st.out_vecs.resize(static_cast<size_t>(nout));

    if (st.split_out) {
        for (int j = 0; j < nout; ++j) {
            signal_setmultiout(&sp[out_base + j], 1);
            st.out_vecs[static_cast<size_t>(j)] = sp[out_base + j]->s_vec;
        }
    } else {
        signal_setmultiout(&sp[out_base], nout);
        t_sample* base = sp[out_base]->s_vec;
        for (int j = 0; j < nout; ++j) {
            st.out_vecs[static_cast<size_t>(j)] = base + static_cast<size_t>(j * st.block);
        }
    }

    dsp_add(st.sig_mode ? performSignal : performControl, 1, x);
}

// ---------------------------------------------------------------- messages & presets

t_symbol* parsePresetName(int argc, const t_atom* argv) {
    std::string name;
    bool inside = false;
    for (int i = 0; i < argc; ++i) {
        char word[MAXPDSTRING];
        atom_string(&argv[i], word, sizeof(word));
        if (argv[i].a_type == A_SYMBOL && atom_getsymbol(&argv[i])->s_name[0] == '@') {
            inside = !std::strcmp(word, "@presetname");
        } else if (inside) {
            name += (name.empty() ? "" : " ") +
                    std::string(argv[i].a_type == A_SYMBOL ? atom_getsymbol(&argv[i])->s_name : word);
        }
    }
    return name.empty() ? nullptr : gensym(name.c_str());
}

void setOrder(AmbEnc* x, int ord, bool fromCreation = false) {
    if (ord < 0 || ord > amb::kMaxOrder) {
        pd_error(x, "gr.amb.enc~: invalid order %d, must be between 0 and %d", ord, amb::kMaxOrder);
        return;
    }
    State& st = x->st;
    if (!fromCreation && st.split_out && ord != st.order) {
        pd_error(x, "gr.amb.enc~: cannot change @ord at run time when @split 1 is active");
        return;
    }
    if (ord == st.order) return;
    st.order = ord;
    markAllDirty(st);
    std::fill(st.sh_valid.begin(), st.sh_valid.end(), 0);
    if (!fromCreation && !st.split_out && st.dsp_nout > 0 && amb::channelsForOrder(st.order) != st.dsp_nout) {
        canvas_update_dsp();
    }
}

void handlePosMessage(AmbEnc* x, bool isPolar2D, int argc, const t_atom* argv) {
    State& st = x->st;
    // polar: <ch|all> <azi> <rho> [<time_ms> [<easing> [<p1> [<p2>]]]]
    // pos:   <ch|all> <azi> <elev> [<rho> [<time_ms> [<easing> [<p1> [<p2>]]]]]
    if (argc < 3) return;
    const bool toAll = (argv[0].a_type == A_SYMBOL &&
                        (!std::strcmp(atom_getsymbol(&argv[0])->s_name, "all") ||
                         !std::strcmp(atom_getsymbol(&argv[0])->s_name, "*")));
    int ch = 0;
    if (!toAll) {
        if (argv[0].a_type != A_FLOAT) return;
        ch = static_cast<int>(atom_getfloat(&argv[0]));
        if (ch < 0 || ch >= kMaxSources) {
            pd_error(x, "gr.amb.enc~: channel %d out of range (0..%d)", ch, kMaxSources - 1);
            return;
        }
    }
    if (argv[1].a_type != A_FLOAT || argv[2].a_type != A_FLOAT) return;

    if (isPolar2D) {
        const float az = atom_getfloat(&argv[1]);
        const float rh = atom_getfloat(&argv[2]);
        const float ms = (argc >= 4 && argv[3].a_type == A_FLOAT) ? atom_getfloat(&argv[3]) : st.default_line_ms;
        const amb::EaseSpec spec = parseOptionalEase(st, argc, argv, 4);
        if (toAll) {
            applyParamToAll(st, kAzi, az, ms, spec, false);
            applyParamToAll(st, kRho, rh, ms, spec, false);
            if (st.scene) st.scene->publishSources(collectSources(st));
        } else {
            applyParamToChannel(st, kAzi, ch, az, ms, spec, false);
            applyParamToChannel(st, kRho, ch, rh, ms, spec, false);
            publishSourceIdx(st, ch, ms);
        }
    } else {
        const float az = atom_getfloat(&argv[1]);
        const float el = atom_getfloat(&argv[2]);
        const bool hasRho = (argc >= 4 && argv[3].a_type == A_FLOAT);
        const float rh = hasRho ? atom_getfloat(&argv[3]) : 1.0f;
        const float ms = (argc >= 5 && argv[4].a_type == A_FLOAT) ? atom_getfloat(&argv[4]) : st.default_line_ms;
        const amb::EaseSpec spec = parseOptionalEase(st, argc, argv, 5);
        if (toAll) {
            applyParamToAll(st, kAzi, az, ms, spec, false);
            applyParamToAll(st, kElev, el, ms, spec, false);
            if (hasRho) applyParamToAll(st, kRho, rh, ms, spec, false);
            if (st.scene) st.scene->publishSources(collectSources(st));
        } else {
            applyParamToChannel(st, kAzi, ch, az, ms, spec, false);
            applyParamToChannel(st, kElev, ch, el, ms, spec, false);
            if (hasRho) applyParamToChannel(st, kRho, ch, rh, ms, spec, false);
            publishSourceIdx(st, ch, ms);
        }
    }
}

void ambEncAnything(AmbEnc* x, t_symbol* s, int argc, t_atom* argv) {
    if (!s) return;
    State& st = x->st;
    const std::string m = s->s_name;
    const float a0 = (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : 0.0f;

    if (m == "scene") {
        if (st.scene) {
            const std::string before = st.scene->scene_name;
            st.scene->setScene(argc > 0 ? atomToString(argv[0]) : "none", st.canvas, false);
            if (st.scene->scene_name != before) releaseUnlisted(st);
        }
    } else if (m == "azi" || m == "az" || m == "azimuth") {
        handleParamMessage(x, kAzi, argc, argv);
    } else if (m == "elev" || m == "el" || m == "elevation") {
        handleParamMessage(x, kElev, argc, argv);
    } else if (m == "rho" || m == "radius" || m == "distance") {
        handleParamMessage(x, kRho, argc, argv);
    } else if (m == "spread") {
        handleParamMessage(x, kSpread, argc, argv);
    } else if (m == "active" && argc >= 2) {
        const bool toAll = (argv[0].a_type == A_SYMBOL &&
                            (!std::strcmp(atom_getsymbol(&argv[0])->s_name, "all") ||
                             !std::strcmp(atom_getsymbol(&argv[0])->s_name, "*")));
        const bool on = argv[1].a_type == A_FLOAT ? (atom_getfloat(&argv[1]) != 0.0f) : true;
        if (toAll) {
            applyActive(st, -1, on);
            if (st.scene) st.scene->publishSources(collectSources(st));
        } else if (argv[0].a_type == A_FLOAT) {
            const int ch = static_cast<int>(atom_getfloat(&argv[0]));
            if (ch < 0 || ch >= kMaxSources) pd_error(x, "gr.amb.enc~: channel %d out of range (0..%d)", ch, kMaxSources - 1);
            else {
                applyActive(st, ch, on);
                if (st.scene) st.scene->publishSourceActive(ch, on);
            }
        }
    } else if (m == "polar") {
        handlePosMessage(x, true, argc, argv);
    } else if (m == "pos" || m == "source") {
        handlePosMessage(x, false, argc, argv);
    } else if ((m == "ord" || m == "order") && argc > 0 && argv[0].a_type == A_FLOAT) {
        setOrder(x, static_cast<int>(a0));
    } else if (m == "norm" && argc > 0) {
        amb::Norm parsed = st.norm;
        if (argv[0].a_type == A_SYMBOL && amb::parseNorm(atom_getsymbol(&argv[0])->s_name, parsed)) {
            st.norm = parsed;
            markAllDirty(st);
        } else if (argv[0].a_type == A_FLOAT) {
            const int idx = std::clamp(static_cast<int>(a0), 0, 2);
            st.norm = static_cast<amb::Norm>(idx);
            markAllDirty(st);
        } else {
            pd_error(x, "gr.amb.enc~: unknown normalization (expected sn3d, n3d or maxn)");
        }
    } else if (m == "dist") {
        st.use_dist = (argc == 0) || (a0 != 0.0f);
        markAllDirty(st);
    } else if (m == "rolloff" && argc > 0 && argv[0].a_type == A_FLOAT) {
        st.rolloff_db = std::max(0.0f, a0);
        markAllDirty(st);
    } else if (m == "gain" && argc > 0 && argv[0].a_type == A_FLOAT) {
        st.master_gain = a0;
        markAllDirty(st);
    } else if (m == "linems" && argc > 0 && argv[0].a_type == A_FLOAT) {
        st.default_line_ms = std::max(0.0f, a0);
    } else if (m == "easing" || m == "curve" || m == "reasing") {
        st.default_easing = (argc > 0) ? atomToString(argv[0]) : "linear";
        if (st.default_easing.empty() || st.default_easing == "line") st.default_easing = "linear";
        st.default_p1 = (argc > 1 && argv[1].a_type == A_FLOAT) ? atom_getfloat(&argv[1]) : 0.0f;
        st.default_p2 = (argc > 2 && argv[2].a_type == A_FLOAT) ? atom_getfloat(&argv[2]) : 0.0f;
    } else if (m == "stop") {
        if (argc > 0 && argv[0].a_type == A_FLOAT) {
            const int ch = static_cast<int>(a0);
            if (ch >= 0 && ch < kMaxSources) {
                for (int p = 0; p < 3; ++p) st.sources[static_cast<size_t>(ch)].p[p].stop();
            }
        } else {
            for (auto& src : st.sources) {
                for (int p = 0; p < 3; ++p) src.p[p].stop();
            }
        }
    } else if (m == "reset") {
        for (auto& src : st.sources) {
            src.p[kAzi].setImmediate(0.0f);
            src.p[kElev].setImmediate(0.0f);
            src.p[kRho].setImmediate(1.0f);
            src.p[kSpread].setImmediate(0.0f);
            src.act.setImmediate(1.0f);
            src.dirty = true;
            src.unlisted = false;
        }
        if (st.scene) st.scene->publishSources(collectSources(st));
    } else {
        pd_error(x, "gr.amb.enc~: no method for \"%s\"", s->s_name);
    }
}

void ambEncPreset(AmbEnc* x, t_symbol*, int argc, t_atom* argv) {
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
        if (!receiver->s_thing) return;
        auto sendSym = [&](const char* sel, const char* val) {
            t_atom a[2];
            SETSYMBOL(&a[0], gensym(sel));
            SETSYMBOL(&a[1], gensym(val));
            pd_typedmess(receiver->s_thing, gensym("data"), 2, a);
        };
        auto sendNum = [&](const char* sel, float val) {
            t_atom a[2];
            SETSYMBOL(&a[0], gensym(sel));
            SETFLOAT(&a[1], val);
            pd_typedmess(receiver->s_thing, gensym("data"), 2, a);
        };
        sendNum("ord", static_cast<float>(st.order));
        sendSym("norm", amb::normName(st.norm));
        sendNum("dist", st.use_dist ? 1.0f : 0.0f);
        sendNum("rolloff", st.rolloff_db);
        sendNum("gain", st.master_gain);
        sendNum("linems", st.default_line_ms);
        if (st.default_p1 != 0.0f || st.default_p2 != 0.0f) {
            t_atom a[4];
            SETSYMBOL(&a[0], gensym("easing"));
            SETSYMBOL(&a[1], gensym(st.default_easing.c_str()));
            SETFLOAT(&a[2], st.default_p1);
            SETFLOAT(&a[3], st.default_p2);
            pd_typedmess(receiver->s_thing, gensym("data"), 4, a);
        } else {
            sendSym("easing", st.default_easing.c_str());
        }

        if (!st.sig_mode && (!st.scene || !st.scene->active())) {
            t_atom rst;
            SETSYMBOL(&rst, gensym("reset"));
            pd_typedmess(receiver->s_thing, gensym("data"), 1, &rst);
            for (int ch = 0; ch < kMaxSources; ++ch) {
                const auto& src = st.sources[static_cast<size_t>(ch)];
                if (!src.isDefault()) {
                    t_atom a[6];
                    SETSYMBOL(&a[0], gensym("pos"));
                    SETFLOAT(&a[1], static_cast<t_float>(ch));
                    SETFLOAT(&a[2], src.p[kAzi].cur);
                    SETFLOAT(&a[3], src.p[kElev].cur);
                    SETFLOAT(&a[4], src.p[kRho].cur);
                    SETFLOAT(&a[5], 0.0f);
                    pd_typedmess(receiver->s_thing, gensym("data"), 6, a);
                    if (src.p[kSpread].cur != 0.0f) {
                        t_atom sp[4];
                        SETSYMBOL(&sp[0], gensym("spread"));
                        SETFLOAT(&sp[1], static_cast<t_float>(ch));
                        SETFLOAT(&sp[2], src.p[kSpread].cur);
                        SETFLOAT(&sp[3], 0.0f);
                        pd_typedmess(receiver->s_thing, gensym("data"), 4, sp);
                    }
                    if (src.act.cur < 0.5f) {
                        t_atom ac[3];
                        SETSYMBOL(&ac[0], gensym("active"));
                        SETFLOAT(&ac[1], static_cast<t_float>(ch));
                        SETFLOAT(&ac[2], 0.0f);
                        pd_typedmess(receiver->s_thing, gensym("data"), 3, ac);
                    }
                }
            }
        }
    } else if (what == "set") {
        ambEncAnything(x, atom_getsymbol(&argv[1]), argc - 2, argv + 2);
    }
}

// ---------------------------------------------------------------- lifecycle

void parseArgs(AmbEnc* x, int argc, const t_atom* argv) {
    State& st = x->st;
    int i = 0;
    int pos = 0;
    for (; i < argc; ++i) {
        if (argv[i].a_type == A_FLOAT) {
            if (pos == 0) setOrder(x, static_cast<int>(atom_getfloat(&argv[i])), true);
            ++pos;
            continue;
        }
        const char* w = atom_getsymbol(&argv[i])->s_name;
        if (w[0] == '@') break;
        amb::Norm parsed = st.norm;
        if (amb::parseNorm(w, parsed)) st.norm = parsed;
        else if (!std::strcmp(w, "sig")) st.sig_mode = true;
        else pd_error(x, "gr.amb.enc~: unknown argument \"%s\"", w);
    }

    while (i < argc) {
        const std::string key = atom_getsymbol(&argv[i])->s_name;
        const int first = ++i;
        while (i < argc && !(argv[i].a_type == A_SYMBOL && atom_getsymbol(&argv[i])->s_name[0] == '@')) ++i;
        const int n = i - first;
        const float f0 = (n > 0 && argv[first].a_type == A_FLOAT) ? atom_getfloat(&argv[first]) : 0.0f;

        if ((key == "@ord" || key == "@order") && n > 0 && argv[first].a_type == A_FLOAT) {
            setOrder(x, static_cast<int>(f0), true);
        } else if (key == "@norm" && n > 0) {
            amb::Norm parsed = st.norm;
            if (argv[first].a_type == A_SYMBOL && amb::parseNorm(atom_getsymbol(&argv[first])->s_name, parsed)) {
                st.norm = parsed;
            } else if (argv[first].a_type == A_FLOAT) {
                st.norm = static_cast<amb::Norm>(std::clamp(static_cast<int>(f0), 0, 2));
            } else {
                pd_error(x, "gr.amb.enc~: invalid @norm (expected sn3d, n3d or maxn)");
            }
        } else if (key == "@sig") {
            st.sig_mode = (n == 0) || (f0 != 0.0f);
        } else if (key == "@split") {
            st.split_out = (n == 0) || (f0 != 0.0f);
        } else if (key == "@dist") {
            st.use_dist = (n == 0) || (f0 != 0.0f);
        } else if (key == "@rolloff" && n > 0 && argv[first].a_type == A_FLOAT) {
            st.rolloff_db = std::max(0.0f, f0);
        } else if (key == "@gain" && n > 0 && argv[first].a_type == A_FLOAT) {
            st.master_gain = f0;
        } else if (key == "@linems" && n > 0 && argv[first].a_type == A_FLOAT) {
            st.default_line_ms = std::max(0.0f, f0);
        } else if ((key == "@easing" || key == "@curve" || key == "@reasing") && n > 0) {
            st.default_easing = atomToString(argv[first]);
            if (st.default_easing.empty() || st.default_easing == "line") st.default_easing = "linear";
            st.default_p1 = (n > 1 && argv[first + 1].a_type == A_FLOAT) ? atom_getfloat(&argv[first + 1]) : 0.0f;
            st.default_p2 = (n > 2 && argv[first + 2].a_type == A_FLOAT) ? atom_getfloat(&argv[first + 2]) : 0.0f;
        } else if (key == "@scene") {
            if (n > 0) st.initial_scene = atomToString(argv[first]);
        } else if (key == "@presetname") {
            continue;
        } else {
            pd_error(x, "gr.amb.enc~: unknown or incomplete attribute %s", key.c_str());
        }
    }
}

void initScene(AmbEnc* x) {
    State& st = x->st;
    gramsci::scene::Callbacks cb;
    cb.getSpeakersPrio = []() -> int { return gramsci::scene::PrioNone; };
    cb.getSourcesPrio = []() -> int { return gramsci::scene::PrioNone; };
    cb.onSrcFull = [x](const std::vector<gramsci::spk::Source>& list) {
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
            const bool curAct = targetVal(st.sources[i].act) >= 0.5f;
            if (snap || curAct != list[i].active) applyActive(st, ch, list[i].active);
        }
        muteUnlisted(st, n);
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
        if ((targetVal(st.sources[static_cast<size_t>(idx)].act) >= 0.5f) != active) applyActive(st, idx, active);
    };
    cb.onSrcActive = [x](int idx, bool active) {
        if (idx >= 0 && idx < kMaxSources) applyActive(x->st, idx, active);
    };
    st.scene = new gramsci::scene::Client();
    st.scene->init(gramsci::scene::Role::Enc, std::move(cb));
    if (!st.initial_scene.empty()) st.scene->setScene(st.initial_scene, st.canvas, false);
}

void* ambEncNew(t_symbol*, int argc, t_atom* argv) {
    AmbEnc* x = reinterpret_cast<AmbEnc*>(pd_new(amb_enc_class));
    x->dummy_f = 0.0f;
    new (&x->st) State();

    State& st = x->st;
    st.canvas = canvas_getcurrent();
    st.sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
    amb::tables();   // initialize recurrence tables up front

    parseArgs(x, argc, argv);
    initScene(x);
    st.preset_name = parsePresetName(argc, argv);

    if (st.sig_mode) {
        signalinlet_new(&x->obj, 0.0f);   // azi~
        signalinlet_new(&x->obj, 0.0f);   // elev~
        signalinlet_new(&x->obj, 1.0f);   // rho~
    } else {
        st.proxies.reserve(3);
        for (int p = 0; p < 3; ++p) {
            auto* px = reinterpret_cast<ProxyInlet*>(pd_new(proxy_class));
            px->owner = x;
            px->param = p;
            st.proxies.push_back(px);
            inlet_new(&x->obj, &px->pd, nullptr, nullptr);
        }
    }

    const int n_outlets = st.split_out ? amb::channelsForOrder(st.order) : 1;
    st.outlets.reserve(static_cast<size_t>(n_outlets));
    for (int j = 0; j < n_outlets; ++j) {
        st.outlets.push_back(outlet_new(&x->obj, &s_signal));
    }

    return x;
}

void ambEncFree(AmbEnc* x) {
    delete x->st.scene;
    x->st.scene = nullptr;
    for (auto* px : x->st.proxies) {
        if (px) pd_free(&px->pd);
    }
    x->st.~State();
}

t_newmethod constructor(void* (*f)(t_symbol*, int, t_atom*)) {
    return reinterpret_cast<t_newmethod>(reinterpret_cast<void*>(f));
}

void registerAmbEnc() {
    static bool done = false;
    if (done) return;
    done = true;

    proxy_class = class_new(gensym("_gramsci_amb_enc_proxy"), nullptr, nullptr,
                            sizeof(ProxyInlet), CLASS_PD, A_NULL);
    class_addfloat(proxy_class, reinterpret_cast<t_method>(proxyFloat));
    class_addlist(proxy_class, reinterpret_cast<t_method>(proxyList));
    class_addanything(proxy_class, reinterpret_cast<t_method>(proxyAnything));

    amb_enc_class = class_new(gensym("gr.amb.enc~"), constructor(ambEncNew),
                              reinterpret_cast<t_method>(ambEncFree), sizeof(AmbEnc),
                              CLASS_DEFAULT | CLASS_MULTICHANNEL, A_GIMME, 0);
    CLASS_MAINSIGNALIN(amb_enc_class, AmbEnc, dummy_f);
    class_addmethod(amb_enc_class, reinterpret_cast<t_method>(ambEncDsp), gensym("dsp"), A_CANT, 0);
    class_addanything(amb_enc_class, reinterpret_cast<t_method>(ambEncAnything));
    class_addmethod(amb_enc_class, reinterpret_cast<t_method>(ambEncPreset), gensym("gr-preset"), A_GIMME, 0);
    class_sethelpsymbol(amb_enc_class, gensym("gr.amb.enc~"));
}

}  // namespace

extern "C" void setup_gr0x2eamb0x2eenc_tilde(void) { registerAmbEnc(); }
extern "C" void setup_gr0x2eamb0x2eenc0x7e(void) { registerAmbEnc(); }
