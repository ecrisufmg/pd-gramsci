/**
 * @file amb_dec_tilde.cpp
 * @brief gr.spat.amb.dec~ (alias gr.amb.dec~) - Ambisonics decoder to loudspeakers and stereo (ACN, orders 0..8)
 *
 * One multichannel Ambisonics inlet, one multichannel outlet with the loudspeaker feeds (or separate outlets
 * with @split) and a control outlet for info / dump. The decoding order follows the number of input channels.
 *
 * Sources of the decoder: a built-in layout, a ring, a list of speaker directions, a matrix, or a JSON file
 * (the "Decoder" and "LoudspeakerLayout" objects used by the IEM plug-in suite, whose channel numbers count
 * from 1; everything else here counts from 0).
 *
 * Methods: allrad (default), sad (sampling), vmic (virtual microphones, default of the stereo layout).
 *
 * Attributes: @layout @ring @pairs @azimuths @speakers @imaginary @imaggain @method @weights @norm @ord @angle
 *             @pattern @beamorder @gain @ramp @route @sub @subfreq @subgain @bass @file @split @presetname.
 */

#include "m_pd.h"
#include "gr_fopen.h"
#include "gr_dec_box.h"
#include "gr_amb.h"
#include "gr_amb_design.h"
#include "gr_bass.h"
#include "gr_scene.h"
#include "gr_spk.h"
#include "../third_party/nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

namespace amb = gramsci::amb;
using json = nlohmann::json;

constexpr int kStride = amb::kMaxChannels;
constexpr int kMaxOutputs = 256;
const char* const kObj = "gr.amb.dec~";

enum class Method { Auto = -1, AllRad = 0, Sad = 1, Vmic = 2 };
enum class Source { Layout = 0, Custom = 1, Fixed = 2 };

const char* methodName(Method m) {
    switch (m) {
        case Method::AllRad: return "allrad";
        case Method::Sad:    return "sad";
        case Method::Vmic:   return "vmic";
        default:             return "auto";
    }
}

using Crossover = gramsci::bass::Crossover;

struct State {
    t_canvas* canvas = nullptr;
    bool initializing = true;

    // what is decoded
    Source source = Source::Layout;
    std::string layout = "stereo";
    int ring = 0;
    double ring_offset = 0.0;
    std::vector<amb::Speaker> speakers;         // real speakers (Layout / Custom, or the layout of a file)
    std::vector<amb::Speaker> imaginary;        // imaginary speakers given by the user or a file
    amb::Matrix fixed;                          // Fixed source: N3D input, no order weights
    amb::Weights fixed_weights = amb::Weights::Basic;
    double fixed_energy = 0.0;                  // diffuse field energy of the matrix as it was given
    std::vector<int> fixed_route;
    std::string file;
    bool file_layout_only = false;

    // settings
    Method method = Method::Auto;
    int weights = -1;                           // -1: auto
    amb::Norm norm = amb::Norm::SN3D;
    int order_limit = -1;                       // -1: from the input
    double angle = 90.0;
    double pattern = 0.5;
    int beam_order = 1;
    float gain = 1.0f;
    float ramp_ms = 20.0f;
    std::vector<int> route;
    std::vector<float> radii;
    bool align_on = true;
    bool delay_comp = true;
    bool gain_comp = true;
    float align_unit = 1.0f;
    bool unit_explicit = false;
    float c_speed = 343.0f;
    float exp_val = 1.0f;
    float maxdelay_ms = 200.0f;
    bool align_active = false;
    std::array<float, kMaxOutputs> tgt_delay{}, tgt_gain{}, cur_delay{}, cur_gain{};
    std::array<unsigned char, kMaxOutputs> ch_valid{};
    int align_ramp_rem = 0;
    int align_buf_len = 0, align_mask = 0, align_write_pos = 0;
    float max_delay_samples = 9600.0f;
    std::vector<float> align_buf;
    bool maxdelay_warned = false;
    int sub_channel = -1;
    float sub_freq = 80.0f;
    float sub_gain = 1.0f;
    bool bass_manage = false;
    double imag_gain = 1.0;
    t_symbol* preset_name = nullptr;
    bool split_out = false;

    // design
    amb::Matrix base;                           // order 8, N3D (generated methods)
    std::vector<amb::Speaker> auto_imaginary;
    bool base_dirty = true;
    amb::Matrix effective;                      // speakers x K of the current order, N3D, without gain
    int effective_order = 0;

    // DSP
    double sr = 48000.0;
    int block = 64;
    int nin = 0;                                // input channels (0: DSP has not run yet)
    int dsp_nout = 0;
    t_sample* in = nullptr;
    std::vector<t_sample*> out_vecs;
    std::vector<t_sample> scratch;
    std::vector<t_sample> sub_buffer;
    std::vector<float> cur, tgt;                // nout x kStride
    int ramp_left = 0;
    float sub_cur = 0.0f, sub_tgt = 0.0f;
    Crossover lowpass;
    std::vector<Crossover> highpass;

    std::vector<t_outlet*> signal_outlets;
    t_outlet* info = nullptr;
    gramsci::Gate gate;                         // mute

    t_clock* scene_clock = nullptr;
    gramsci::scene::Client* scene = nullptr;
    std::vector<gramsci::spk::Speaker> scene_spk;
    std::string initial_scene;
    bool spk_rejected_warned = false;
};

struct AmbDec {                 // the decoder; the object around it is DecBox, at the end of the file
    State st;
};

void update(AmbDec* x, bool immediate = false);
amb::Speaker speaker(double az, double el, int channel);

void onSceneClock(AmbDec* x) {
    if (x->st.base_dirty) update(x, false);
}

void applySceneSpeakers(AmbDec* x) {
    State& st = x->st;
    std::vector<amb::Speaker> realSpk;
    std::vector<amb::Speaker> imagSpk;
    std::vector<int> nextRoute;
    std::vector<float> nextRadii;
    bool customRoute = false;
    int r = 0;
    for (const auto& s : st.scene_spk) {
        if (s.imaginary) {
            amb::Speaker im = speaker(s.az, s.el, -1);
            im.imaginary = true;
            im.gain = s.gain;
            imagSpk.push_back(im);
        } else {
            const int ch = s.channel >= 0 ? s.channel : r;
            if (s.channel >= 0 && s.channel != r) customRoute = true;
            realSpk.push_back(speaker(s.az, s.el, ch));
            nextRoute.push_back(ch);
            nextRadii.push_back(std::clamp(s.r, 0.05f, gramsci::spk::kMaxRadius));
            ++r;
        }
    }
    if (realSpk.empty()) return;
    st.source = Source::Custom;
    st.ring = 0;
    st.layout.clear();
    st.speakers = std::move(realSpk);
    st.imaginary = std::move(imagSpk);
    st.radii = std::move(nextRadii);
    if (customRoute) st.route = std::move(nextRoute);
    else st.route.clear();
    st.base_dirty = true;
    if (st.initializing || st.nin == 0) {
        clock_unset(st.scene_clock);
        update(x, true);
    } else {
        clock_delay(st.scene_clock, 50.0);
    }
}

bool rejectSpkIfEditor(AmbDec* x) {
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

// ---------------------------------------------------------------- layouts

double wrapAzimuth(double a) {
    a = std::fmod(a, 360.0);
    if (a > 180.0) a -= 360.0;
    if (a <= -180.0) a += 360.0;
    return a;
}

amb::Speaker speaker(double az, double el, int channel) {
    amb::Speaker s;
    s.az = az;
    s.el = el;
    s.channel = channel;
    return s;
}

std::vector<amb::Speaker> ringSpeakers(int n, double offset) {
    std::vector<amb::Speaker> out;
    for (int i = 0; i < n; ++i) out.push_back(speaker(wrapAzimuth(offset + i * 360.0 / n), 0.0, i));
    return out;
}

// the layouts of the shared table (gr_spk.h) that the decoder accepts
bool layoutSpeakers(const std::string& name, double angle, std::vector<amb::Speaker>& out) {
    out.clear();
    std::vector<gramsci::spk::LayoutSpeaker> table;
    if (!gramsci::spk::isAmbDecLayout(name) ||
        !gramsci::spk::layoutTable(name, name == "stereo" ? angle : 30.0, table))
        return false;
    for (const auto& s : table) out.push_back(speaker(s.az, s.el, s.channel));
    return true;
}

std::string atomText(const t_atom& a) {
    if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%g", static_cast<double>(atom_getfloat(&a)));
    return buf;
}

// ---------------------------------------------------------------- design

Method effectiveMethod(const State& st) {
    if (st.method != Method::Auto) return st.method;
    return st.source == Source::Layout && st.layout == "stereo" ? Method::Vmic : Method::AllRad;
}

amb::Weights effectiveWeights(const State& st) {
    if (st.source != Source::Fixed && effectiveMethod(st) == Method::Vmic) return amb::Weights::Basic;
    if (st.weights >= 0) return static_cast<amb::Weights>(st.weights);
    return st.source == Source::Fixed ? st.fixed_weights : amb::Weights::MaxRE;
}

int speakerCount(const State& st) {
    return st.source == Source::Fixed ? st.fixed.rows : static_cast<int>(st.speakers.size());
}

int outputChannel(const State& st, int row) {
    const size_t r = static_cast<size_t>(row);
    if (r < st.route.size()) return st.route[r];
    if (st.source == Source::Fixed) return r < st.fixed_route.size() ? st.fixed_route[r] : row;
    return r < st.speakers.size() ? st.speakers[r].channel : row;
}

int outputCount(const State& st) {
    int n = 1;
    for (int r = 0; r < speakerCount(st); ++r) n = std::max(n, outputChannel(st, r) + 1);
    n = std::max(n, st.sub_channel + 1);
    return std::min(n, kMaxOutputs);
}

std::vector<amb::Speaker> allSpeakers(const State& st) {
    std::vector<amb::Speaker> all = st.speakers;
    all.insert(all.end(), st.imaginary.begin(), st.imaginary.end());
    return all;
}

void designBase(AmbDec* x) {
    State& st = x->st;
    st.base_dirty = false;
    st.auto_imaginary.clear();
    st.base = amb::Matrix();
    if (st.source == Source::Fixed) return;
    std::string error;
    bool ok = false;
    const auto all = allSpeakers(st);
    switch (effectiveMethod(st)) {
        case Method::Sad:
            ok = amb::designSampling(all, st.base, error);
            break;
        case Method::Vmic:
            ok = amb::designVirtualMics(all, st.pattern, st.beam_order, st.base, error);
            break;
        default: {
            amb::AllRadInfo info;
            ok = amb::designAllRad(all, st.imag_gain, st.base, info, error);
            st.auto_imaginary = info.imaginary;
            break;
        }
    }
    if (!ok) {
        pd_error(x, "%s: %s", kObj, error.c_str());
        st.base = amb::Matrix();
    }
}

int decodingOrder(const State& st) {
    const int available = st.source == Source::Fixed ? amb::orderFromChannels(st.fixed.cols) : amb::kMaxOrder;
    int order = 0;
    if (st.nin > 0) order = amb::orderFromChannels(st.nin);
    else if (st.order_limit >= 0) order = st.order_limit;
    else order = st.source == Source::Fixed ? available : 1;
    if (st.order_limit >= 0) order = std::min(order, st.order_limit);
    return std::clamp(order, 0, available);
}

void computeEffective(State& st) {
    const int order = decodingOrder(st);
    st.effective_order = order;
    const int k = amb::channelsForOrder(order);
    amb::Matrix narrow;
    const bool beams = st.source != Source::Fixed && effectiveMethod(st) == Method::Vmic;
    if (beams && st.beam_order > order && st.base.rows > 0) {     // a beam cannot exceed the decoding order
        std::string error;
        amb::designVirtualMics(allSpeakers(st), st.pattern, order, narrow, error);
    }
    const amb::Matrix& src = st.source == Source::Fixed ? st.fixed : narrow.rows > 0 ? narrow : st.base;
    if (src.rows < 1 || src.cols < 1) {
        st.effective = amb::Matrix();
        return;
    }
    const auto w = amb::orderWeights(effectiveWeights(st), order, true);
    st.effective = amb::Matrix(src.rows, k);
    for (int r = 0; r < src.rows; ++r) {
        for (int c = 0; c < std::min(k, src.cols); ++c) {
            st.effective.at(r, c) = src.at(r, c) * w[static_cast<size_t>(amb::isqrtInt(c))];
        }
    }
    double scale = 1.0;
    if (st.source == Source::Fixed) {
        double e = 0.0;
        for (double v : st.effective.v) e += v * v;
        if (e > 0.0 && st.fixed_energy > 0.0) scale = std::sqrt(st.fixed_energy / e);
    } else if (effectiveMethod(st) != Method::Vmic) {
        // a source in the direction of any speaker comes out at unit energy at most
        const double peak = amb::peakGainAtSpeakers(st.effective, st.speakers);
        if (peak > 0.0) scale = 1.0 / peak;
    }
    for (double& v : st.effective.v) v *= scale;
}

double toN3D(amb::Norm norm, int c) {
    return std::sqrt(2.0 * amb::isqrtInt(c) + 1.0) / amb::normFactorFromSN3D(norm, c);
}

int nextPow2(int v) {
    int p = 64;
    while (p < v && p < (1 << 22)) p <<= 1;
    return p;
}

void recomputeAlign(AmbDec* x, bool immediate) {
    State& st = x->st;
    const int nspk = speakerCount(st);
    float rmax = 0.0f;
    bool anyDiff = false;
    float firstR = -1.0f;
    for (int r = 0; r < nspk; ++r) {
        const float rad = (r < static_cast<int>(st.radii.size()))
                              ? std::clamp(st.radii[static_cast<size_t>(r)], 0.05f, gramsci::spk::kMaxRadius)
                              : 1.0f;
        rmax = std::max(rmax, rad);
        if (firstR < 0.0f) firstR = rad;
        else if (std::fabs(rad - firstR) > 1e-5f) anyDiff = true;
    }
    if (rmax <= 0.0f) rmax = 1.0f;

    st.align_active = st.align_on && (st.delay_comp || st.gain_comp) && anyDiff;
    st.tgt_delay.fill(0.0f);
    st.tgt_gain.fill(1.0f);

    const float cap = std::max(0.0f, static_cast<float>(st.maxdelay_ms * 0.001 * st.sr));
    bool overflow = false;
    if (st.align_active) {
        for (int r = 0; r < nspk; ++r) {
            const int ch = outputChannel(st, r);
            if (ch < 0 || ch >= kMaxOutputs) continue;
            const float rad = (r < static_cast<int>(st.radii.size()))
                                  ? std::clamp(st.radii[static_cast<size_t>(r)], 0.05f, gramsci::spk::kMaxRadius)
                                  : 1.0f;
            float dSamp = 0.0f;
            if (st.delay_comp) {
                const double sec = (static_cast<double>(rmax) - static_cast<double>(rad)) *
                                   static_cast<double>(st.align_unit) / static_cast<double>(st.c_speed);
                dSamp = static_cast<float>(std::max(0.0, sec * st.sr));
                if (dSamp > cap) {
                    overflow = true;
                    dSamp = cap;
                }
            }
            const float g = st.gain_comp ? std::pow(rad / rmax, st.exp_val) : 1.0f;
            st.tgt_delay[static_cast<size_t>(ch)] = dSamp;
            st.tgt_gain[static_cast<size_t>(ch)] = g;
        }
    }

    if (overflow && !st.maxdelay_warned && !st.initializing) {
        st.maxdelay_warned = true;
        pd_error(x, "%s: required delay exceeds @maxdelay (%g ms); clamped", kObj, st.maxdelay_ms);
    } else if (!overflow) {
        st.maxdelay_warned = false;
    }

    if (!immediate && st.nin > 0 && st.ramp_ms > 0.0f) {
        st.align_ramp_rem = std::max(1, static_cast<int>(std::llround(static_cast<double>(st.ramp_ms) * 0.001 * st.sr)));
    } else if (immediate || st.nin == 0 || st.ramp_ms <= 0.0f) {
        st.cur_delay = st.tgt_delay;
        st.cur_gain = st.tgt_gain;
        st.align_ramp_rem = 0;
    }
}

// Redesigns if needed and sets the matrix the DSP moves to
void update(AmbDec* x, bool immediate) {
    State& st = x->st;
    if (st.initializing) return;
    if (st.base_dirty) designBase(x);
    computeEffective(st);

    const int nout = outputCount(st);
    const size_t size = static_cast<size_t>(nout) * kStride;
    const bool resized = st.tgt.size() != size;
    st.cur.resize(size, 0.0f);
    st.tgt.assign(size, 0.0f);
    for (int r = 0; r < st.effective.rows; ++r) {
        const int ch = outputChannel(st, r);
        if (ch < 0 || ch >= nout) continue;
        for (int c = 0; c < st.effective.cols; ++c) {
            st.tgt[static_cast<size_t>(ch * kStride + c)] +=
                static_cast<float>(st.effective.at(r, c) * toN3D(st.norm, c) * st.gain);
        }
    }
    // the subwoofer takes W; in MaxN it comes in at -3 dB
    st.sub_tgt = st.sub_gain * st.gain * static_cast<float>(1.0 / amb::normFactorFromSN3D(st.norm, 0));
    st.lowpass.design(false, st.sub_freq, st.sr);
    st.highpass.resize(static_cast<size_t>(nout));
    for (auto& f : st.highpass) f.design(true, st.sub_freq, st.sr);

    st.ramp_left = static_cast<int>(std::llround(std::max(0.0f, st.ramp_ms) * 0.001 * st.sr));
    if (immediate || resized || st.ramp_left <= 0 || st.nin == 0) {
        st.cur = st.tgt;
        st.sub_cur = st.sub_tgt;
        st.ramp_left = 0;
    }
    recomputeAlign(x, immediate || resized);
    if (st.nin > 0 && st.dsp_nout != nout) {
        if (st.split_out && nout > static_cast<int>(st.signal_outlets.size())) {
            pd_error(x, "%s: with @split the object keeps its %d outlets; create it again for %d channels", kObj,
                     static_cast<int>(st.signal_outlets.size()), nout);
            st.dsp_nout = nout;                     // reported once
        } else if (!st.split_out) {
            canvas_update_dsp();
        }
    }
}

// ---------------------------------------------------------------- DSP

t_int* perform(t_int* w) {
    AmbDec* x = reinterpret_cast<AmbDec*>(w[1]);
    State& st = x->st;
    const int n = st.block;
    const int k = std::min(st.nin, kStride);
    const int nout = static_cast<int>(st.out_vecs.size());
    if (st.gate.skip(st.out_vecs.data(), nout, n)) return w + 2;
    std::memcpy(st.scratch.data(), st.in, static_cast<size_t>(k * n) * sizeof(t_sample));
    for (t_sample* o : st.out_vecs) std::memset(o, 0, static_cast<size_t>(n) * sizeof(t_sample));
    const int rows = std::min(nout, static_cast<int>(st.tgt.size() / kStride));

    const float frac = st.ramp_left > 0 ? std::min(1.0f, static_cast<float>(n) / st.ramp_left) : 0.0f;
    const bool arrived = st.ramp_left > 0 && st.ramp_left <= n;
    for (int o = 0; o < rows; ++o) {
        t_sample* out = st.out_vecs[static_cast<size_t>(o)];
        float* cur = st.cur.data() + static_cast<size_t>(o) * kStride;
        const float* tgt = st.tgt.data() + static_cast<size_t>(o) * kStride;
        for (int c = 0; c < k; ++c) {
            const float g0 = cur[c];
            const float g1 = arrived ? tgt[c] : g0 + (tgt[c] - g0) * frac;
            cur[c] = g1;
            if (g0 == 0.0f && g1 == 0.0f) continue;
            const t_sample* in = st.scratch.data() + static_cast<size_t>(c * n);
            if (g0 == g1) {
                for (int i = 0; i < n; ++i) out[i] += in[i] * g0;
            } else {
                const float step = (g1 - g0) / n;
                float g = g0;
                for (int i = 0; i < n; ++i) {
                    g += step;
                    out[i] += in[i] * g;
                }
            }
        }
    }
    const float sub0 = st.sub_cur;
    st.sub_cur = arrived ? st.sub_tgt : sub0 + (st.sub_tgt - sub0) * frac;
    if (st.ramp_left > 0) st.ramp_left = std::max(0, st.ramp_left - n);

    if (st.sub_channel >= 0 && st.sub_channel < nout && k > 0) {
        if (st.bass_manage) {
            for (int r = 0; r < speakerCount(st); ++r) {
                const int ch = outputChannel(st, r);
                bool first = ch >= 0 && ch < nout && ch != st.sub_channel && ch < static_cast<int>(st.highpass.size());
                for (int q = 0; q < r && first; ++q) first = outputChannel(st, q) != ch;
                if (first) st.highpass[static_cast<size_t>(ch)].process(st.out_vecs[static_cast<size_t>(ch)], n);
            }
        }
        const float step = (st.sub_cur - sub0) / n;
        float g = sub0;
        for (int i = 0; i < n; ++i) {
            g += step;
            st.sub_buffer[static_cast<size_t>(i)] = st.scratch[static_cast<size_t>(i)] * g;
        }
        st.lowpass.process(st.sub_buffer.data(), n);
        t_sample* out = st.out_vecs[static_cast<size_t>(st.sub_channel)];
        for (int i = 0; i < n; ++i) out[i] += st.sub_buffer[static_cast<size_t>(i)];
    }
    if ((st.align_active || st.align_ramp_rem > 0) && st.align_buf_len > 0) {
        const bool ramping = st.align_ramp_rem > 0;
        const bool arrived = ramping && st.align_ramp_rem <= n;
        const float aFrac = ramping ? std::min(1.0f, static_cast<float>(n) / static_cast<float>(st.align_ramp_rem)) : 1.0f;
        const float invN = 1.0f / static_cast<float>(n);
        const int mask = st.align_mask;
        const int wp0 = st.align_write_pos;
        const float dCap = st.max_delay_samples;
        const int ach = std::min(nout, static_cast<int>(st.align_buf.size() / static_cast<size_t>(st.align_buf_len)));
        for (int ch = 0; ch < ach; ++ch) {
            const size_t uc = static_cast<size_t>(ch);
            if (!st.ch_valid[uc]) {
                st.cur_delay[uc] = st.tgt_delay[uc];
                st.cur_gain[uc] = st.tgt_gain[uc];
                st.ch_valid[uc] = 1;
            }
            const float d0 = st.cur_delay[uc];
            const float d1 = (!ramping || arrived) ? st.tgt_delay[uc] : d0 + (st.tgt_delay[uc] - d0) * aFrac;
            const float g0 = st.cur_gain[uc];
            const float g1 = (!ramping || arrived) ? st.tgt_gain[uc] : g0 + (st.tgt_gain[uc] - g0) * aFrac;
            st.cur_delay[uc] = d1;
            st.cur_gain[uc] = g1;
            float* buf = st.align_buf.data() + uc * static_cast<size_t>(st.align_buf_len);
            t_sample* outC = st.out_vecs[uc];
            const float stepD = (d1 - d0) * invN;
            const float stepG = (g1 - g0) * invN;
            const bool constD = (d0 == d1);
            const bool constG = (g0 == g1);
            float d = d0;
            float g = g0;
            for (int s = 0; s < n; ++s) {
                const int wp = (wp0 + s) & mask;
                buf[wp] = static_cast<float>(outC[s]);
                if (!constD) d += stepD;
                if (!constG) g += stepG;
                const float dc = std::clamp(d, 0.0f, dCap);
                const int dInt = static_cast<int>(dc);
                const float f = dc - static_cast<float>(dInt);
                const float y0 = buf[(wp - dInt) & mask];
                const float y1 = f > 0.0f ? buf[(wp - dInt - 1) & mask] : y0;
                outC[s] = static_cast<t_sample>((y0 + (y1 - y0) * f) * g);
            }
        }
        st.align_write_pos = (wp0 + n) & mask;
        if (st.align_ramp_rem > 0) st.align_ramp_rem = std::max(0, st.align_ramp_rem - n);
    }
    st.gate.apply(st.out_vecs.data(), nout, n);
    return w + 2;
}

void ambDecDsp(AmbDec* x, t_signal** sp) {
    State& st = x->st;
    st.sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
    st.block = std::max(1, sp[0]->s_n);
    st.nin = std::max(1, sp[0]->s_nchans);
    st.in = sp[0]->s_vec;
    st.scratch.resize(static_cast<size_t>(std::min(st.nin, kStride) * st.block));
    st.sub_buffer.resize(static_cast<size_t>(st.block));

    if (st.base_dirty) designBase(x);
    const int wanted = outputCount(st);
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
        for (int j = 0; j < nout; ++j) {
            st.out_vecs[static_cast<size_t>(j)] = sp[1]->s_vec + static_cast<size_t>(j * st.block);
        }
    }
    update(x, true);
    st.max_delay_samples = static_cast<float>(std::max(1.0, st.maxdelay_ms * 0.001 * st.sr));
    const int wantLen = nextPow2(static_cast<int>(std::ceil(st.max_delay_samples)) + 4);
    if (wantLen > st.align_buf_len || static_cast<int>(st.align_buf.size()) < nout * wantLen) {
        st.align_buf_len = std::max(st.align_buf_len, wantLen);
        st.align_mask = st.align_buf_len - 1;
        st.align_buf.assign(static_cast<size_t>(nout * st.align_buf_len), 0.0f);
        st.align_write_pos = 0;
    }
    st.ch_valid.fill(0);
    st.lowpass.reset();
    for (auto& f : st.highpass) f.reset();
    dsp_add(perform, 1, x);
}

// ---------------------------------------------------------------- JSON files

std::string resolvePath(const State& st, const std::string& name) {
    char buf[MAXPDSTRING];
    canvas_makefilename(st.canvas, name.c_str(), buf, MAXPDSTRING);
    if (FILE* f = gramsci::fopenUtf8(buf, "rb")) {
        std::fclose(f);
        return buf;
    }
    char dir[MAXPDSTRING];
    char* file = nullptr;
    const int fd = canvas_open(st.canvas, name.c_str(), "", dir, &file, MAXPDSTRING, 1);
    if (fd >= 0) {
        sys_close(fd);
        return std::string(dir) + "/" + file;
    }
    return buf;
}

bool setFixed(AmbDec* x, amb::Matrix m, amb::Norm expected, amb::Weights weights, bool applied) {
    const int order = amb::orderFromChannels(m.cols);
    if (m.rows < 1 || m.rows > amb::kMaxSpeakers || m.cols < 1 || m.cols > amb::kMaxChannels ||
        amb::channelsForOrder(order) != m.cols) {
        pd_error(x, "%s: a decoder matrix has 1..%d rows and (order + 1)^2 columns, not %d x %d", kObj,
                 amb::kMaxSpeakers, m.rows, m.cols);
        return false;
    }
    State& st = x->st;
    const auto raw = amb::orderWeights(weights, order, false);
    const auto full = amb::orderWeights(weights, order, true);
    double energy = 0.0;
    for (int r = 0; r < m.rows; ++r) {
        for (int c = 0; c < m.cols; ++c) {
            const size_t l = static_cast<size_t>(amb::isqrtInt(c));
            const double v = m.at(r, c) / toN3D(expected, c);
            const double meant = applied ? v : v * full[l];
            energy += meant * meant;
            m.at(r, c) = applied && std::fabs(raw[l]) > 1e-9 ? v / raw[l] : v;
        }
    }
    st.fixed = std::move(m);
    st.fixed_weights = weights;
    st.fixed_energy = energy;
    st.fixed_route.clear();
    st.source = Source::Fixed;
    st.route.clear();
    st.speakers.clear();
    st.imaginary.clear();
    st.base_dirty = true;
    return true;
}

bool parseLayoutJson(const json& j, std::vector<amb::Speaker>& real, std::vector<amb::Speaker>& imaginary) {
    const json* list = j.contains("Loudspeakers") ? &j["Loudspeakers"]
                     : j.contains("Elements")     ? &j["Elements"]
                                                  : nullptr;
    if (!list || !list->is_array()) return false;
    for (const json& e : *list) {
        amb::Speaker s;
        s.az = e.at("Azimuth").get<double>();
        s.el = e.at("Elevation").get<double>();
        s.imaginary = e.value("IsImaginary", false);
        s.gain = e.value("Gain", 1.0);
        s.channel = s.imaginary ? -1 : e.value("Channel", static_cast<int>(real.size()) + 1) - 1;
        if (s.imaginary) {
            imaginary.push_back(s);
        } else {
            if (s.channel < 0 || s.channel >= kMaxOutputs) return false;
            real.push_back(s);
        }
    }
    return !real.empty() && real.size() + imaginary.size() <= static_cast<size_t>(amb::kMaxSpeakers);
}

bool readFile(AmbDec* x, const std::string& name, bool layoutOnly) {
    State& st = x->st;
    const std::string path = resolvePath(st, name);
    FILE* f = gramsci::fopenUtf8(path.c_str(), "rb");
    if (!f) {
        pd_error(x, "%s: cannot open %s", kObj, name.c_str());
        return false;
    }
    std::string text;
    char chunk[4096];
    size_t got = 0;
    while ((got = std::fread(chunk, 1, sizeof(chunk), f)) > 0 && text.size() < (16u << 20)) text.append(chunk, got);
    std::fclose(f);

    try {
        const json root = json::parse(text);
        std::vector<amb::Speaker> real, imaginary;
        const char* layoutKey = root.contains("LoudspeakerLayout") ? "LoudspeakerLayout"
                              : root.contains("GenericLayout")     ? "GenericLayout"
                                                                   : nullptr;
        const bool hasLayout = layoutKey && parseLayoutJson(root[layoutKey], real, imaginary);
        if (root.contains("Decoder") && !(layoutOnly && hasLayout)) {
            const json& d = root["Decoder"];
            const json& rows = d.at("Matrix");
            if (!rows.is_array() || rows.empty() || rows.size() > amb::kMaxSpeakers) {
                pd_error(x, "%s: %s: invalid decoder matrix", kObj, name.c_str());
                return false;
            }
            const size_t cols = rows.at(0).size();
            if (cols > amb::kMaxChannels) {
                pd_error(x, "%s: %s: matrix of an order above %d", kObj, name.c_str(), amb::kMaxOrder);
                return false;
            }
            amb::Matrix m(static_cast<int>(rows.size()), static_cast<int>(cols));
            for (int r = 0; r < m.rows; ++r) {
                const json& row = rows.at(static_cast<size_t>(r));
                if (row.size() != cols) {
                    pd_error(x, "%s: %s: matrix rows of different lengths", kObj, name.c_str());
                    return false;
                }
                for (int c = 0; c < m.cols; ++c) m.at(r, c) = row.at(static_cast<size_t>(c)).get<double>();
            }
            amb::Norm expected = amb::Norm::N3D;
            if (!amb::parseNorm(d.value("ExpectedInputNormalization", "").c_str(), expected)) {
                pd_error(x, "%s: %s: missing ExpectedInputNormalization", kObj, name.c_str());
                return false;
            }
            amb::Weights weights = amb::Weights::Basic;
            amb::parseWeights(d.value("Weights", "none"), weights);
            std::vector<int> routing;
            if (d.contains("Routing")) {
                for (const json& v : d["Routing"]) routing.push_back(v.get<int>() - 1);
                bool ok = routing.size() == rows.size();
                for (int ch : routing) ok = ok && ch >= 0 && ch < kMaxOutputs;
                if (!ok) {
                    pd_error(x, "%s: %s: invalid Routing", kObj, name.c_str());
                    return false;
                }
            }
            if (!setFixed(x, std::move(m), expected, weights, d.value("WeightsAlreadyApplied", false))) return false;
            st.fixed_route = std::move(routing);
            if (d.contains("SubwooferChannel")) {
                const int ch = d["SubwooferChannel"].get<int>() - 1;
                if (ch >= 0 && ch < kMaxOutputs) st.sub_channel = ch;
            }
            // speaker directions are kept only for info and write
            if (hasLayout && static_cast<int>(real.size()) == st.fixed.rows) {
                st.speakers = real;
                st.imaginary = imaginary;
            }
        } else if (hasLayout) {
            st.source = Source::Custom;
            st.speakers = real;
            st.imaginary = imaginary;
            st.route.clear();
            st.base_dirty = true;
        } else {
            pd_error(x, "%s: %s: no \"Decoder\" or valid \"LoudspeakerLayout\"", kObj, name.c_str());
            return false;
        }
    } catch (const std::exception& e) {
        pd_error(x, "%s: %s: %s", kObj, name.c_str(), e.what());
        return false;
    }
    st.file = name;
    st.file_layout_only = layoutOnly;
    return true;
}

void writeFile(AmbDec* x, const std::string& name) {
    State& st = x->st;
    if (st.base_dirty) designBase(x);
    computeEffective(st);
    if (st.effective.rows < 1) {
        pd_error(x, "%s: nothing to write", kObj);
        return;
    }
    const amb::Weights weights = effectiveWeights(st);
    const auto w = amb::orderWeights(weights, st.effective_order, true);
    json matrix = json::array(), routing = json::array();
    for (int r = 0; r < st.effective.rows; ++r) {
        json row = json::array();
        for (int c = 0; c < st.effective.cols; ++c) {
            const double d = w[static_cast<size_t>(amb::isqrtInt(c))];
            row.push_back(std::fabs(d) > 1e-12 ? st.effective.at(r, c) / d : 0.0);
        }
        matrix.push_back(row);
        routing.push_back(outputChannel(st, r) + 1);        // the file format counts from 1
    }
    json decoder = {
        {"Name", "gr.amb.dec~"},
        {"Description", "Order " + std::to_string(st.effective_order) + " decoder"},
        {"ExpectedInputNormalization", "n3d"},
        {"Weights", weights == amb::Weights::MaxRE ? "maxrE" : weights == amb::Weights::InPhase ? "inPhase" : "none"},
        {"WeightsAlreadyApplied", false},
        {"Matrix", matrix},
        {"Routing", routing},
    };
    if (st.sub_channel >= 0) decoder["SubwooferChannel"] = st.sub_channel + 1;
    json root = {{"Name", "gr.amb.dec~"}, {"Description", "Written by gr.amb.dec~"}, {"Decoder", decoder}};

    if (static_cast<int>(st.speakers.size()) == st.effective.rows) {
        json list = json::array();
        int next = outputCount(st);
        auto add = [&](const amb::Speaker& s, int channel) {
            list.push_back({{"Azimuth", s.az}, {"Elevation", s.el}, {"Radius", 1.0}, {"IsImaginary", s.imaginary},
                            {"Channel", channel + 1}, {"Gain", s.imaginary ? s.gain : 1.0}});
        };
        for (int r = 0; r < static_cast<int>(st.speakers.size()); ++r) add(st.speakers[static_cast<size_t>(r)], outputChannel(st, r));
        for (const auto& s : st.imaginary) add(s, next++);
        for (const auto& s : st.auto_imaginary) add(s, next++);
        root["LoudspeakerLayout"] = {{"Name", "gr.amb.dec~"}, {"Loudspeakers", list}};
    }

    char path[MAXPDSTRING];
    canvas_makefilename(st.canvas, name.c_str(), path, MAXPDSTRING);
    FILE* f = gramsci::fopenUtf8(path, "wb");
    if (!f) {
        pd_error(x, "%s: cannot write %s", kObj, path);
        return;
    }
    const std::string text = root.dump(1);
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    if (std::fclose(f) != 0 || !ok) pd_error(x, "%s: error writing %s", kObj, path);
}

// ---------------------------------------------------------------- control output

void send(t_outlet* o, const char* selector, const std::vector<t_atom>& a) {
    outlet_anything(o, gensym(selector), static_cast<int>(a.size()), const_cast<t_atom*>(a.data()));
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

const char* sourceName(const State& st) {
    if (st.source == Source::Fixed) return "matrix";
    if (st.source == Source::Custom) return "custom";
    return st.ring > 0 ? "ring" : st.layout.c_str();
}

void outputInfo(AmbDec* x) {
    State& st = x->st;
    if (st.base_dirty) designBase(x);
    computeEffective(st);
    // copies: the receivers of these messages may change the object
    std::vector<std::pair<std::string, std::vector<t_atom>>> out;
    out.push_back({"layout", {sAtom(sourceName(st))}});
    out.push_back({"method", {sAtom(st.source == Source::Fixed ? "matrix" : methodName(effectiveMethod(st)))}});
    out.push_back({"weights", {sAtom(amb::weightsName(effectiveWeights(st)))}});
    out.push_back({"norm", {sAtom(amb::normName(st.norm))}});
    out.push_back({"order", {fAtom(st.effective_order)}});
    out.push_back({"channels", {fAtom(outputCount(st))}});
    out.push_back({"speakers", {fAtom(speakerCount(st))}});
    for (int r = 0; r < speakerCount(st); ++r) {
        if (r < static_cast<int>(st.speakers.size())) {
            const auto& s = st.speakers[static_cast<size_t>(r)];
            const float rad = (r < static_cast<int>(st.radii.size())) ? st.radii[static_cast<size_t>(r)] : 1.0f;
            out.push_back({"speaker", {fAtom(r), fAtom(s.az), fAtom(s.el), fAtom(outputChannel(st, r)), fAtom(rad)}});
        }
    }
    for (const auto* list : {&st.imaginary, &st.auto_imaginary}) {
        for (const auto& s : *list) out.push_back({"imaginary", {fAtom(s.az), fAtom(s.el), fAtom(s.gain)}});
    }
    if (st.sub_channel >= 0) out.push_back({"sub", {fAtom(st.sub_channel), fAtom(st.sub_freq)}});
    for (const auto& m : out) send(st.info, m.first.c_str(), m.second);
}

// matrix <speaker> <value per ACN channel>: the gains in use, input normalization and master gain included
void outputMatrix(AmbDec* x) {
    State& st = x->st;
    if (st.base_dirty) designBase(x);
    computeEffective(st);
    std::vector<std::vector<t_atom>> rows;
    for (int r = 0; r < st.effective.rows; ++r) {
        std::vector<t_atom> a{fAtom(r)};
        for (int c = 0; c < st.effective.cols; ++c) {
            a.push_back(fAtom(st.effective.at(r, c) * toN3D(st.norm, c) * st.gain));
        }
        rows.push_back(std::move(a));
    }
    for (const auto& a : rows) send(st.info, "matrix", a);
}

// ---------------------------------------------------------------- messages

bool allFloats(int argc, const t_atom* argv) {
    for (int i = 0; i < argc; ++i) {
        if (argv[i].a_type != A_FLOAT) return false;
    }
    return true;
}

bool setLayout(AmbDec* x, const std::string& given) {
    State& st = x->st;
    const std::string name = given == "5" ? "5.0" : given == "7" ? "7.0" : given;
    std::vector<amb::Speaker> speakers;
    if (!layoutSpeakers(name, st.angle, speakers)) {
        pd_error(x, "%s: unknown layout \"%s\" (stereo, stereo_allrad, quad, 5.0, 5.1, 7.0, 7.1, 5.1.4, 7.1.4, "
                 "hexagon, octagon, cube; add _pairs to renumber in left/right pairs)", kObj, given.c_str());
        return false;
    }
    st.source = Source::Layout;
    st.layout = name;
    st.ring = 0;
    st.speakers = std::move(speakers);
    st.imaginary.clear();
    st.radii.clear();
    st.route.clear();
    st.base_dirty = true;
    return true;
}

void setCustom(State& st, std::vector<amb::Speaker> speakers) {
    st.source = Source::Custom;
    st.ring = 0;
    st.speakers = std::move(speakers);
    st.radii.clear();
    st.route.clear();
    st.base_dirty = true;
}

// Returns false for an unknown selector
bool handle(AmbDec* x, const std::string& m, int argc, const t_atom* argv) {
    State& st = x->st;
    const bool num = argc > 0 && argv[0].a_type == A_FLOAT;
    const float a0 = num ? atom_getfloat(&argv[0]) : 0.0f;
    auto need = [&](bool ok, const char* usage) {
        if (!ok) pd_error(x, "%s: usage: %s", kObj, usage);
        return ok;
    };

    if (m == "scene") {
        if (st.scene) st.scene->setScene(argc > 0 ? atomText(argv[0]) : "none", st.canvas, false);
        return true;
    }
    if (m == "layout") {
        if (rejectSpkIfEditor(x)) return true;
        if (need(argc >= 1, "layout <name>")) setLayout(x, atomText(argv[0]));
    } else if (m == "ring") {
        if (rejectSpkIfEditor(x)) return true;
        if (need(num && a0 >= 1 && a0 <= amb::kMaxSpeakers, "ring <speakers> [<azimuth of speaker 0>]")) {
            const double offset = argc > 1 ? atom_getfloat(const_cast<t_atom*>(&argv[1])) : 0.0;
            setCustom(st, ringSpeakers(static_cast<int>(a0), offset));
            st.source = Source::Layout;
            st.layout = "ring";
            st.ring = static_cast<int>(a0);
            st.ring_offset = offset;
            st.imaginary.clear();
        }
    } else if (m == "pairs") {
        // rows of two speakers from the front to the back: even channels left, odd ones right (0-based)
        if (rejectSpkIfEditor(x)) return true;
        if (need(num && a0 >= 1 && a0 <= amb::kMaxSpeakers / 2 && allFloats(argc, argv),
                 "pairs <rows> [<front az>=30] [<back az>=150] [<elevation>=0]")) {
            const auto arg = [&](int i, float d) { return argc > i ? atom_getfloat(const_cast<t_atom*>(&argv[i])) : d; };
            const auto sp = gramsci::spk::speakerPairs(static_cast<int>(a0), arg(1, 30.0f), arg(2, 150.0f), arg(3, 0.0f));
            std::vector<amb::Speaker> s;
            for (size_t i = 0; i < sp.size(); ++i) s.push_back(speaker(sp[i].az, sp[i].el, static_cast<int>(i)));
            setCustom(st, std::move(s));
        }
    } else if (m == "azimuths") {
        if (rejectSpkIfEditor(x)) return true;
        if (need(argc >= 1 && argc <= amb::kMaxSpeakers && allFloats(argc, argv), "azimuths <az0> <az1> ...")) {
            std::vector<amb::Speaker> s;
            for (int i = 0; i < argc; ++i) s.push_back(speaker(atom_getfloat(const_cast<t_atom*>(&argv[i])), 0.0, i));
            setCustom(st, std::move(s));
        }
    } else if (m == "speakers") {
        if (rejectSpkIfEditor(x)) return true;
        if (need(argc >= 2 && argc % 2 == 0 && argc / 2 <= amb::kMaxSpeakers && allFloats(argc, argv),
                 "speakers <az0> <el0> <az1> <el1> ...")) {
            std::vector<amb::Speaker> s;
            for (int i = 0; i < argc; i += 2) {
                s.push_back(speaker(atom_getfloat(const_cast<t_atom*>(&argv[i])),
                                    atom_getfloat(const_cast<t_atom*>(&argv[i + 1])), i / 2));
            }
            setCustom(st, std::move(s));
        }
    } else if (m == "speakers3d") {
        if (rejectSpkIfEditor(x)) return true;
        if (need(argc >= 3 && argc % 3 == 0 && argc / 3 <= amb::kMaxSpeakers && allFloats(argc, argv),
                 "speakers3d <az0> <el0> <r0> ...")) {
            std::vector<amb::Speaker> s;
            std::vector<float> rad;
            for (int i = 0; i < argc; i += 3) {
                s.push_back(speaker(atom_getfloat(const_cast<t_atom*>(&argv[i])),
                                    atom_getfloat(const_cast<t_atom*>(&argv[i + 1])), i / 3));
                rad.push_back(std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[i + 2])), 0.05f, gramsci::spk::kMaxRadius));
            }
            setCustom(st, std::move(s));
            st.radii = std::move(rad);
            if (!st.initializing && st.info) {
                std::vector<t_atom> a;
                for (float v : st.radii) a.push_back(fAtom(v));
                send(st.info, "radii", a);
            }
        }
    } else if (m == "radii") {
        if (rejectSpkIfEditor(x)) return true;
        if (need(argc >= 1 && allFloats(argc, argv), "radii <r0> [<r1> ...]")) {
            const int nspk = speakerCount(st);
            std::vector<float> rad(static_cast<size_t>(nspk), 1.0f);
            for (int i = 0; i < argc && i < nspk; ++i)
                rad[static_cast<size_t>(i)] = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[i])), 0.05f, gramsci::spk::kMaxRadius);
            st.radii = std::move(rad);
            if (!st.initializing && st.info) {
                std::vector<t_atom> a;
                for (float v : st.radii) a.push_back(fAtom(v));
                send(st.info, "radii", a);
            }
        }
    } else if (m == "speaker") {
        if (rejectSpkIfEditor(x)) return true;
        const int i = static_cast<int>(a0);
        if (need(argc >= 2 && allFloats(argc, argv) && st.source != Source::Fixed && i >= 0 &&
                     i <= static_cast<int>(st.speakers.size()) && i < amb::kMaxSpeakers,
                 "speaker <index> <azimuth> [<elevation>] [<radius>] (index up to the number of speakers)")) {
            std::vector<amb::Speaker> s = st.speakers;
            std::vector<float> rad = st.radii;
            if (i == static_cast<int>(s.size())) s.push_back(speaker(0, 0, i));
            s[static_cast<size_t>(i)].az = atom_getfloat(const_cast<t_atom*>(&argv[1]));
            if (argc > 2) s[static_cast<size_t>(i)].el = atom_getfloat(const_cast<t_atom*>(&argv[2]));
            if (argc > 3) {
                if (rad.size() < s.size()) rad.resize(s.size(), 1.0f);
                rad[static_cast<size_t>(i)] = std::clamp(atom_getfloat(const_cast<t_atom*>(&argv[3])), 0.05f, gramsci::spk::kMaxRadius);
            }
            const auto route = st.route;
            setCustom(st, std::move(s));
            st.route = route;
            st.radii = std::move(rad);
        }
    } else if (m == "imaginary") {
        if (rejectSpkIfEditor(x)) return true;
        if (argc >= 1 && atomText(argv[0]) == "clear") {
            st.imaginary.clear();
            st.base_dirty = true;
        } else if (need(argc >= 2 && allFloats(argc, argv) &&
                            st.imaginary.size() < static_cast<size_t>(amb::kMaxSpeakers),
                        "imaginary <azimuth> <elevation> [<gain 0..1>] | imaginary clear")) {
            amb::Speaker s = speaker(a0, atom_getfloat(const_cast<t_atom*>(&argv[1])), -1);
            s.imaginary = true;
            s.gain = argc > 2 ? atom_getfloat(const_cast<t_atom*>(&argv[2])) : st.imag_gain;
            st.imaginary.push_back(s);
            st.base_dirty = true;
        }
    } else if (m == "imaggain") {
        if (need(num, "imaggain <0..1>")) {
            st.imag_gain = std::clamp(static_cast<double>(a0), 0.0, 1.0);
            st.base_dirty = true;
        }
    } else if (m == "method") {
        const std::string v = argc > 0 ? atomText(argv[0]) : "";
        const Method before = st.method;
        if (v == "allrad") st.method = Method::AllRad;
        else if (v == "sad") st.method = Method::Sad;
        else if (v == "vmic") st.method = Method::Vmic;
        else if (need(v == "auto", "method <auto|allrad|sad|vmic>")) st.method = Method::Auto;
        if (st.method != before) st.base_dirty = true;
    } else if (m == "weights") {
        const std::string v = argc > 0 ? atomText(argv[0]) : "";
        amb::Weights parsed;
        if (v == "auto") st.weights = -1;
        else if (need(amb::parseWeights(v, parsed), "weights <auto|basic|maxre|inphase>")) st.weights = static_cast<int>(parsed);
    } else if (m == "norm") {
        amb::Norm parsed;
        if (need(argc > 0 && amb::parseNorm(atomText(argv[0]).c_str(), parsed), "norm <sn3d|n3d|maxn>")) st.norm = parsed;
    } else if (m == "ord" || m == "order") {
        if (argc > 0 && atomText(argv[0]) == "auto") st.order_limit = -1;
        else if (need(num && a0 >= -1 && a0 <= amb::kMaxOrder, "ord <auto|0..8>")) st.order_limit = static_cast<int>(a0);
    } else if (m == "angle") {
        if (need(num, "angle <degrees> (half angle of the stereo layout)")) {
            st.angle = std::clamp(static_cast<double>(a0), 0.0, 180.0);
            if (st.source == Source::Layout && st.layout == "stereo") {
                // 0 or 180 would put both microphones in the same direction
                const double a = std::clamp(st.angle, 1.0, 179.0);
                layoutSpeakers(st.layout, a, st.speakers);
                st.base_dirty = true;
            }
        }
    } else if (m == "pattern") {
        if (need(num, "pattern <0..1> (0 omni, 0.5 cardioid, 1 figure of eight)")) {
            st.pattern = std::clamp(static_cast<double>(a0), 0.0, 1.0);
            st.base_dirty = true;
        }
    } else if (m == "beamorder") {
        if (need(num, "beamorder <0..8>")) {
            st.beam_order = std::clamp(static_cast<int>(a0), 0, amb::kMaxOrder);
            st.base_dirty = true;
        }
    } else if (m == "gain") {
        if (need(num, "gain <linear> [<ramp ms>]")) {
            st.gain = std::isfinite(a0) ? a0 : 0.0f;
            if (argc > 1 && argv[1].a_type == A_FLOAT && !st.initializing) {
                const float keep = st.ramp_ms;
                st.ramp_ms = std::max(0.0f, atom_getfloat(const_cast<t_atom*>(&argv[1])));
                update(x);
                st.ramp_ms = keep;
                return true;
            }
        }
    } else if (m == "ramp") {
        if (need(num, "ramp <ms>")) st.ramp_ms = std::max(0.0f, a0);
        return true;
    } else if (m == "route") {
        if (rejectSpkIfEditor(x)) return true;
        if (argc == 1 && atomText(argv[0]) == "auto") {
            st.route.clear();
        } else {
            bool ok = argc == speakerCount(st) && allFloats(argc, argv);
            std::vector<int> r;
            for (int i = 0; ok && i < argc; ++i) {
                r.push_back(static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[i]))));
                ok = r.back() >= 0 && r.back() < kMaxOutputs;
            }
            if (!need(ok, "route <auto | one output channel per speaker>")) return true;
            st.route = std::move(r);
        }
    } else if (m == "sub") {
        if (argc > 0 && atomText(argv[0]) == "off") {
            st.sub_channel = -1;
        } else if (need(num && a0 >= -1 && a0 < kMaxOutputs, "sub <channel|-1|off> [<crossover Hz>]")) {
            st.sub_channel = static_cast<int>(a0);
            if (argc > 1) st.sub_freq = std::max(10.0f, atom_getfloat(const_cast<t_atom*>(&argv[1])));
        }
    } else if (m == "subfreq") {
        if (need(num, "subfreq <Hz>")) st.sub_freq = std::max(10.0f, a0);
    } else if (m == "subgain") {
        if (need(num, "subgain <linear>")) st.sub_gain = a0;
    } else if (m == "bass") {
        st.bass_manage = argc == 0 || a0 != 0.0f;
        for (auto& f : st.highpass) f.reset();
    } else if (m == "matrix") {
        if (rejectSpkIfEditor(x)) return true;
        const int rows = num ? static_cast<int>(a0) : 0;
        const int cols = argc > 1 ? static_cast<int>(atom_getfloat(const_cast<t_atom*>(&argv[1]))) : 0;
        if (need(rows > 0 && cols > 0 && rows <= amb::kMaxSpeakers && cols <= amb::kMaxChannels &&
                     argc == 2 + rows * cols && allFloats(argc, argv),
                 "matrix <speakers> <ACN channels> <values, one speaker after the other>")) {
            amb::Matrix mat(rows, cols);
            for (int i = 0; i < rows * cols; ++i) mat.v[static_cast<size_t>(i)] = atom_getfloat(const_cast<t_atom*>(&argv[2 + i]));
            if (setFixed(x, std::move(mat), st.norm, amb::Weights::Basic, false)) st.file.clear();
        }
    } else if (m == "read" || m == "file") {
        if (rejectSpkIfEditor(x)) return true;
        if (need(argc >= 1 && argv[0].a_type == A_SYMBOL, "read <file.json> [layout]")) {
            readFile(x, atomText(argv[0]), argc > 1 && atomText(argv[1]) == "layout");
        }
    } else if (m == "write") {
        if (need(argc >= 1 && argv[0].a_type == A_SYMBOL, "write <file.json>")) writeFile(x, atomText(argv[0]));
        return true;
    } else if (m == "align") {
        st.align_on = argc == 0 || a0 != 0.0f;
    } else if (m == "delaycomp" || m == "delay") {
        st.delay_comp = argc == 0 || a0 != 0.0f;
    } else if (m == "gaincomp") {
        st.gain_comp = argc == 0 || a0 != 0.0f;
    } else if (m == "unit") {
        if (need(num && a0 > 0.0f, "unit <metres per unit>")) {
            st.align_unit = std::clamp(a0, 1e-4f, 1000.0f);
            st.unit_explicit = true;
        }
    } else if (m == "c" || m == "speed") {
        if (need(num && a0 > 0.0f, "c <speed of sound m/s>")) st.c_speed = std::clamp(a0, 50.0f, 2000.0f);
    } else if (m == "exp") {
        if (need(num, "exp <exponent>")) st.exp_val = std::clamp(a0, 0.0f, 4.0f);
    } else if (m == "maxdelay") {
        if (need(num && a0 > 0.0f, "maxdelay <ms>")) st.maxdelay_ms = std::clamp(a0, 1.0f, 5000.0f);
    } else if (m == "info") {
        outputInfo(x);
        return true;
    } else if (m == "dump") {
        outputMatrix(x);
        return true;
    } else {
        return false;
    }
    update(x);
    return true;
}

void ambDecAnything(AmbDec* x, t_symbol* s, int argc, t_atom* argv) {
    if (s && !handle(x, s->s_name, argc, argv)) pd_error(x, "%s: no method for \"%s\"", kObj, s->s_name);
}

void ambDecPreset(AmbDec* x, t_symbol*, int argc, t_atom* argv) {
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
        auto data = [&](const char* selector, std::vector<t_atom> a) {
            a.insert(a.begin(), sAtom(selector));
            if (receiver->s_thing) pd_typedmess(receiver->s_thing, gensym("data"), static_cast<int>(a.size()), a.data());
        };
        // settings used while building the source come first
        data("angle", {fAtom(st.angle)});
        data("imaggain", {fAtom(st.imag_gain)});
        if (!st.scene || !st.scene->active()) {
            if (st.source == Source::Fixed && !st.file.empty()) {
                std::vector<t_atom> a{sAtom(st.file.c_str())};
                if (st.file_layout_only) a.push_back(sAtom("layout"));
                data("read", a);
            } else if (st.source == Source::Layout && st.ring > 0) {
                data("ring", {fAtom(st.ring), fAtom(st.ring_offset)});
            } else if (st.source == Source::Layout) {
                data("layout", {sAtom(st.layout.c_str())});
            } else if (st.source == Source::Custom) {
                std::vector<t_atom> a;
                for (const auto& s : st.speakers) {
                    a.push_back(fAtom(s.az));
                    a.push_back(fAtom(s.el));
                }
                data("speakers", a);
            } else {
                // the matrix as the "matrix" message takes it: for the current normalization, weights included
                data("norm", {sAtom(amb::normName(st.norm))});
                const auto w = amb::orderWeights(st.fixed_weights, amb::orderFromChannels(st.fixed.cols), true);
                std::vector<t_atom> a{fAtom(st.fixed.rows), fAtom(st.fixed.cols)};
                for (int r = 0; r < st.fixed.rows; ++r) {
                    for (int c = 0; c < st.fixed.cols; ++c) {
                        a.push_back(fAtom(st.fixed.at(r, c) * w[static_cast<size_t>(amb::isqrtInt(c))] * toN3D(st.norm, c)));
                    }
                }
                data("matrix", a);
            }
            data("imaginary", {sAtom("clear")});
            if (st.source != Source::Fixed) {
                for (const auto& s : st.imaginary) data("imaginary", {fAtom(s.az), fAtom(s.el), fAtom(s.gain)});
            }
        }
        data("method", {sAtom(methodName(st.method))});
        // a matrix stored by value already includes the weights of its file
        const bool baked = st.source == Source::Fixed && st.file.empty();
        data("weights", {sAtom(st.weights >= 0 ? amb::weightsName(static_cast<amb::Weights>(st.weights))
                               : baked ? "basic" : "auto")});
        data("norm", {sAtom(amb::normName(st.norm))});
        data("ord", {st.order_limit < 0 ? sAtom("auto") : fAtom(st.order_limit)});
        data("pattern", {fAtom(st.pattern)});
        data("beamorder", {fAtom(st.beam_order)});
        data("ramp", {fAtom(st.ramp_ms)});
        data("gain", {fAtom(st.gain)});
        if (!st.scene || !st.scene->active()) {
            std::vector<t_atom> route;
            for (int ch : st.route) route.push_back(fAtom(ch));
            if (route.empty()) route.push_back(sAtom("auto"));
            data("route", route);
        }
        data("sub", {fAtom(st.sub_channel), fAtom(st.sub_freq)});
        data("subgain", {fAtom(st.sub_gain)});
        data("bass", {fAtom(st.bass_manage ? 1 : 0)});
    } else if (what == "set") {
        ambDecAnything(x, atom_getsymbol(&argv[1]), argc - 2, argv + 2);
    }
}

// ---------------------------------------------------------------- lifecycle

bool isKey(const t_atom& a) { return a.a_type == A_SYMBOL && a.a_w.w_symbol->s_name[0] == '@'; }

void parseArgs(AmbDec* x, int argc, const t_atom* argv) {
    State& st = x->st;
    int i = 0;
    std::string layout;
    for (; i < argc && !isKey(argv[i]); ++i) {
        const std::string w = atomText(argv[i]);
        amb::Norm parsed;
        if (amb::parseNorm(w.c_str(), parsed)) st.norm = parsed;
        else layout = w;
    }
    // @angle and @imaggain take part in building the source, whatever the order of the attributes
    for (int j = i; j + 1 < argc; ++j) {
        if (isKey(argv[j]) && argv[j + 1].a_type == A_FLOAT) {
            const std::string key = atomText(argv[j]).substr(1);
            if (key == "angle" || key == "imaggain") handle(x, key, 1, &argv[j + 1]);
        }
    }
    setLayout(x, "stereo");
    if (!layout.empty()) setLayout(x, layout);

    std::string preset;
    for (int pass = 0; pass < 2; ++pass) {          // the attributes that choose the source come first
        for (int j = i; j < argc;) {
            const std::string key = atomText(argv[j]).substr(1);
            const int first = ++j;
            while (j < argc && !isKey(argv[j])) ++j;
            const int n = j - first;
            const bool source = key == "layout" || key == "ring" || key == "pairs" || key == "azimuths" || key == "speakers" ||
                                key == "speakers3d" || key == "matrix" || key == "file" || key == "read";
            if (source != (pass == 0) || key == "angle" || key == "imaggain") continue;
            if (key == "split") {
                st.split_out = n == 0 || atom_getfloat(const_cast<t_atom*>(&argv[first])) != 0.0f;
            } else if (key == "scene") {
                if (n > 0) st.initial_scene = atomText(argv[first]);
            } else if (key == "presetname") {
                for (int k = first; k < j; ++k) preset += (preset.empty() ? "" : " ") + atomText(argv[k]);
            } else if (key == "info" || key == "dump" || key == "write" || !handle(x, key, n, argv + first)) {
                pd_error(x, "%s: unknown attribute @%s", kObj, key.c_str());
            }
        }
    }
    if (!preset.empty()) st.preset_name = gensym(preset.c_str());
}

void initScene(AmbDec* x) {
    State& st = x->st;
    gramsci::scene::Callbacks cb;
    cb.getSpeakersPrio = []() -> int { return gramsci::scene::PrioNone; };
    cb.getSourcesPrio = []() -> int { return gramsci::scene::PrioNone; };
    cb.onSpkFull = [x](const std::vector<gramsci::spk::Speaker>& list, float unit, int subCh) {
        x->st.scene_spk = list;
        if (!x->st.unit_explicit && unit > 0.0f) x->st.align_unit = unit;
        if (subCh >= 0) x->st.sub_channel = subCh;
        applySceneSpeakers(x);
    };
    cb.onSpkOne = [x](int idx, const gramsci::spk::Speaker& s) {
        if (idx < 0 || idx >= static_cast<int>(x->st.scene_spk.size())) return;
        x->st.scene_spk[static_cast<size_t>(idx)] = s;
        applySceneSpeakers(x);
    };
    st.scene = new gramsci::scene::Client();
    st.scene->init(gramsci::scene::Role::Dec, std::move(cb));
    if (!st.initial_scene.empty()) st.scene->setScene(st.initial_scene, st.canvas, false);
}

// ---------------------------------------------------------------- the object

class DecBox : public gramsci::dec::Box<DecBox> {
public:
    static constexpr const char* kName = "gr.amb.dec~";
    AmbDec core;

    ~DecBox() {
        delete core.st.scene;
        core.st.scene = nullptr;
        if (core.st.scene_clock) clock_free(core.st.scene_clock);
    }

    void create(int argc, t_atom* argv) {
        State& st = core.st;
        st.canvas = canvas_getcurrent();
        st.sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
        st.scene_clock = clock_new(&core, reinterpret_cast<t_method>(onSceneClock));
        amb::tables();
        parseArgs(&core, argc, argv);
        st.initializing = false;
        update(&core, true);
        initScene(&core);
    }
    int signalOutletCount() const { return core.st.split_out ? outputCount(core.st) : 1; }
    int signalChannelCount() const { return outputCount(core.st); }
    void attach(t_outlet** out, int count, t_outlet* info) {
        core.st.signal_outlets.assign(out, out + count);
        core.st.info = info;
    }
    void dsp(t_signal** sp) { ambDecDsp(&core, sp); }
    void message(t_symbol* s, int argc, t_atom* argv) { ambDecAnything(&core, s, argc, argv); }
    void preset(t_symbol* s, int argc, t_atom* argv) { ambDecPreset(&core, s, argc, argv); }
    gramsci::Gate& gate() { return core.st.gate; }
    t_sample* const* outputs(int& count) const {
        count = static_cast<int>(core.st.out_vecs.size());
        return core.st.out_vecs.data();
    }
    int blockSize() const { return core.st.block; }
    void summary(char* text, size_t size) const {
        std::snprintf(text, size, "%d spk", speakerCount(core.st));
    }
};

void registerAmbDec() {
    static bool done = false;
    if (done) return;
    done = true;
    DecBox::registerDecoder();
}

}  // namespace

extern "C" void setup_gr0x2eamb0x2edec_tilde(void) { registerAmbDec(); }
extern "C" void setup_gr0x2eamb0x2edec0x7e(void) { registerAmbDec(); }
