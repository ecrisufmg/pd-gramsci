/**
 * @file amb_binaural_tilde.cpp
 * @brief gr.spat.amb.dec.binaural~ (aliases gr.spat.amb.binaural~, gr.amb.dec.binaural~, gr.amb.binaural~) - binaural renderer of an Ambisonics bus (ACN, orders 1..8) for headphones
 *
 * The filters live in the spherical harmonic domain (dist/gramsci/gr_amb/irsOrd<N>.wav, magnitude least
 * squares fit of a dummy head). The head is left/right symmetric: channels with m >= 0 add to a mid signal and
 * channels with m < 0 to a side signal; left = mid + side, right = mid - side. Convolution is partitioned by
 * the signal block, so it adds no latency, and needs one inverse transform whatever the order.
 *
 * A folder with other filters in the same layout can be used with @irs: one WAVE file per order named
 * irsOrd<N>.wav, with at least (N+1)^2 channels in ACN order, N3D, mid/side as above.
 *
 * Attributes: @ord <auto|1..8> @norm <sn3d|n3d|maxn> @gain <lin> @irs <folder> @eq <file.wav> @split
 *             @presetname <name>.
 */

#include "m_pd.h"
#include "gr_fopen.h"
#include "gr_dec_box.h"
#include "gr_amb.h"
#include "gr_conv.h"
#include "gr_wav.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

namespace amb = gramsci::amb;

constexpr int kMaxBinauralOrder = 8;
const char* const kObj = "gr.amb.binaural~";

struct State {
    t_canvas* canvas = nullptr;
    int order_limit = -1;                       // -1: from the input
    amb::Norm norm = amb::Norm::SN3D;
    float gain = 1.0f;
    std::string irs;                            // empty: the filters shipped with the object
    std::string eq;                             // empty: no headphone equalization
    t_symbol* preset_name = nullptr;
    bool split_out = false;

    // filters
    gramsci::WavData ir_data;                   // file of the order in use, at its own rate
    std::string ir_path;
    int ir_order = 0;                           // 0: nothing loaded
    std::vector<std::vector<float>> eq_data;    // two impulses at the DSP rate
    gramsci::PartitionedConvolver conv, eq_conv;
    gramsci::SpectraSet filters, old_filters, eq_filters;
    bool fade = false;
    int order = 0;                              // order in use
    int old_order = 0;

    // DSP
    double sr = 48000.0;
    int block = 0;
    int nin = 0;
    bool ready = false;                         // the block size can be processed
    t_sample* in = nullptr;
    t_sample* out[2] = {nullptr, nullptr};
    std::vector<t_sample> scratch;
    std::vector<float> spectra;                 // mid and side, re and im
    std::vector<float> faded;                   // two output blocks
    float gain_cur = 1.0f;

    std::vector<t_outlet*> signal_outlets;
    t_outlet* info = nullptr;
    gramsci::Gate gate;                         // mute
};

struct AmbBinaural {            // the decoder; the object around it is BinauralBox, at the end of the file
    State st;
};

t_class* amb_binaural_class = nullptr;

// ---------------------------------------------------------------- files

bool fileExists(const std::string& path) {
    FILE* f = gramsci::fopenUtf8(path.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

// a path relative to the patch, or else found in the search path of Pd
std::string resolvePath(const State& st, const std::string& name) {
    char buf[MAXPDSTRING];
    canvas_makefilename(st.canvas, name.c_str(), buf, MAXPDSTRING);
    if (fileExists(buf)) return buf;
    char dir[MAXPDSTRING];
    char* file = nullptr;
    const int fd = canvas_open(st.canvas, name.c_str(), "", dir, &file, MAXPDSTRING, 1);
    if (fd >= 0) {
        sys_close(fd);
        return std::string(dir) + "/" + file;
    }
    return buf;
}

std::string irFile(const State& st, int order) {
    const std::string name = "irsOrd" + std::to_string(order) + ".wav";
    if (!st.irs.empty()) {
        char buf[MAXPDSTRING];
        canvas_makefilename(st.canvas, st.irs.c_str(), buf, MAXPDSTRING);
        return std::string(buf) + "/" + name;
    }
    const std::string own = std::string(class_gethelpdir(amb_binaural_class)) + "/gr_amb/" + name;
    return fileExists(own) ? own : resolvePath(st, "gr_amb/" + name);
}

int wantedOrder(const State& st) {
    int order = st.nin > 0 ? amb::orderFromChannels(st.nin) : kMaxBinauralOrder;
    if (st.order_limit >= 0) order = std::min(order, st.order_limit);
    return std::clamp(order, 1, kMaxBinauralOrder);     // order 0 uses the first channel of the order 1 set
}

// Loads the file of the wanted order, or of the nearest lower one that exists
bool loadImpulses(AmbBinaural* x, bool force) {
    State& st = x->st;
    const int wanted = wantedOrder(st);
    std::string error = std::string("no irsOrd<N>.wav up to order ") + std::to_string(wanted) +
                        (st.irs.empty() ? " in gr_amb/ next to the external" : " in " + st.irs);
    for (int order = wanted; order >= 1; --order) {
        const std::string path = irFile(st, order);
        if (!force && st.ir_order == order && path == st.ir_path) return true;
        if (!fileExists(path)) continue;
        gramsci::WavData data;
        if (!gramsci::readWav(path, data, error, 1u << 16)) break;
        if (static_cast<int>(data.channels.size()) < amb::channelsForOrder(order)) {
            error = path + ": needs " + std::to_string(amb::channelsForOrder(order)) + " channels";
            break;
        }
        data.channels.resize(static_cast<size_t>(amb::channelsForOrder(order)));
        st.ir_data = std::move(data);
        st.ir_path = path;
        st.ir_order = order;
        return true;
    }
    pd_error(x, "%s: %s", kObj, error.c_str());
    st.ir_data = {};
    st.ir_path.clear();
    st.ir_order = 0;
    return false;
}

bool loadEq(AmbBinaural* x) {
    State& st = x->st;
    st.eq_data.clear();
    if (st.eq.empty()) return true;
    gramsci::WavData data;
    std::string error;
    if (!gramsci::readWav(resolvePath(st, st.eq), data, error, 1u << 16)) {
        pd_error(x, "%s: %s", kObj, error.c_str());
        return false;
    }
    for (size_t c = 0; c < 2; ++c) {
        st.eq_data.push_back(gramsci::resampleImpulse(data.channels[std::min(c, data.channels.size() - 1)],
                                                      data.rate, st.sr));
    }
    return true;
}

// ---------------------------------------------------------------- filter spectra

void buildEq(State& st) {
    st.eq_filters = {};
    if (st.eq_data.empty() || !st.ready) return;
    gramsci::PartitionedConvolver& c = st.eq_conv;
    c.setup(st.block, 2, 1);
    const int parts = c.partitionsFor(st.eq_data[0].size());
    c.setup(st.block, 2, parts);
    st.eq_filters = c.prepare(st.eq_data, parts);
}

// Builds the spectra of the loaded filters; with `crossfade` the next block fades from the previous ones
void buildFilters(State& st, bool crossfade) {
    st.fade = false;
    if (!st.ready || st.ir_order < 1) {
        st.filters = {};
        return;
    }
    std::vector<std::vector<float>> impulses;
    for (const auto& h : st.ir_data.channels) {
        impulses.push_back(gramsci::resampleImpulse(h, st.ir_data.rate, st.sr));
    }
    const int channels = std::min(std::max(st.nin, 1), amb::kMaxChannels);
    const int parts = static_cast<int>((impulses[0].size() + st.block - 1) / st.block);
    const bool keep = crossfade && st.filters.channels > 0 && st.conv.matches(st.block, channels, parts);
    if (keep) {
        st.old_filters = std::move(st.filters);
        st.old_order = st.order;
        st.fade = true;
    } else {
        st.conv.setup(st.block, channels, parts);
    }
    st.filters = st.conv.prepare(impulses, parts);
    st.order = st.ir_order;
}

// ---------------------------------------------------------------- DSP

// mid and side spectra of one filter set, then left and right blocks
void render(State& st, const gramsci::SpectraSet& set, int order, float* left, float* right) {
    const int n = st.block, bins = n + 1;
    float* midRe = st.spectra.data();
    float* midIm = midRe + bins;
    float* sideRe = midIm + bins;
    float* sideIm = sideRe + bins;
    std::fill(st.spectra.begin(), st.spectra.end(), 0.0f);
    // an input of order 0 uses W alone
    const int k = std::min({amb::channelsForOrder(std::min(order, std::max(0, amb::orderFromChannels(st.nin)))),
                            set.channels, st.conv.channelCount()});
    for (int c = 0; c < k; ++c) {
        int l = 0, m = 0;
        amb::acnToLM(c, l, m);
        if (m >= 0) st.conv.accumulate(set, c, c, midRe, midIm);
        else st.conv.accumulate(set, c, c, sideRe, sideIm);
    }
    st.conv.inverse(midRe, midIm, sideRe, sideIm, left, right);
    for (int i = 0; i < n; ++i) {
        const float mid = left[i], side = right[i];
        left[i] = mid + side;
        right[i] = mid - side;
    }
}

t_int* perform(t_int* w) {
    AmbBinaural* x = reinterpret_cast<AmbBinaural*>(w[1]);
    State& st = x->st;
    const int n = static_cast<int>(w[2]);
    if (st.gate.skip(st.out, 2, n)) return w + 3;
    if (!st.ready || st.filters.channels < 1 || n != st.block) {
        for (t_sample* o : st.out) std::memset(o, 0, static_cast<size_t>(n) * sizeof(t_sample));
        return w + 3;
    }
    const int channels = st.conv.channelCount();
    std::memcpy(st.scratch.data(), st.in, static_cast<size_t>(channels * n) * sizeof(t_sample));
    st.conv.advance();
    auto toN3D = [&](int c) {
        return static_cast<float>(std::sqrt(2.0f * amb::isqrtInt(c) + 1.0f) / amb::normFactorFromSN3D(st.norm, c));
    };
    for (int c = 0; c < channels; c += 2) {
        const t_sample* a = st.scratch.data() + static_cast<size_t>(c * n);
        const bool pair = c + 1 < channels;
        st.conv.push(c, a, toN3D(c), pair ? c + 1 : -1, pair ? a + n : a, pair ? toN3D(c + 1) : 0.0f);
    }
    float* left = st.faded.data();
    float* right = left + n;
    render(st, st.filters, st.order, left, right);
    if (st.fade) {
        float* oldLeft = right + n;
        float* oldRight = oldLeft + n;
        render(st, st.old_filters, st.old_order, oldLeft, oldRight);
        for (int i = 0; i < n; ++i) {
            const float t = static_cast<float>(i + 1) / n;
            left[i] = oldLeft[i] + (left[i] - oldLeft[i]) * t;
            right[i] = oldRight[i] + (right[i] - oldRight[i]) * t;
        }
        st.fade = false;
    }
    if (st.eq_filters.channels == 2) {
        const int bins = n + 1;
        st.eq_conv.advance();
        st.eq_conv.push(0, left, 1.0f, 1, right, 1.0f);
        std::fill(st.spectra.begin(), st.spectra.end(), 0.0f);
        float* s = st.spectra.data();
        st.eq_conv.accumulate(st.eq_filters, 0, 0, s, s + bins);
        st.eq_conv.accumulate(st.eq_filters, 1, 1, s + 2 * bins, s + 3 * bins);
        st.eq_conv.inverse(s, s + bins, s + 2 * bins, s + 3 * bins, left, right);
    }
    const float g0 = st.gain_cur, step = (st.gain - g0) / n;
    float g = g0;
    for (int i = 0; i < n; ++i) {
        g += step;
        st.out[0][i] = left[i] * g;
        st.out[1][i] = right[i] * g;
    }
    st.gain_cur = st.gain;
    st.gate.apply(st.out, 2, n);
    return w + 3;
}

void ambBinauralDsp(AmbBinaural* x, t_signal** sp) {
    State& st = x->st;
    const double sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
    const bool newRate = sr != st.sr;
    st.sr = sr;
    st.block = sp[0]->s_n;
    st.nin = std::max(1, sp[0]->s_nchans);
    st.in = sp[0]->s_vec;
    st.ready = st.block > 0 && (st.block & (st.block - 1)) == 0;
    if (!st.ready) pd_error(x, "%s: the block size must be a power of two", kObj);
    st.scratch.assign(static_cast<size_t>(std::min(st.nin, amb::kMaxChannels) * st.block), 0);
    st.spectra.assign(static_cast<size_t>(4 * (st.block + 1)), 0.0f);
    st.faded.assign(static_cast<size_t>(4 * st.block), 0.0f);
    st.gain_cur = st.gain;

    loadImpulses(x, false);
    buildFilters(st, false);
    if (newRate || st.eq_data.empty()) loadEq(x);
    buildEq(st);

    if (st.split_out) {
        for (int j = 0; j < 2; ++j) {
            signal_setmultiout(&sp[1 + j], 1);
            st.out[j] = sp[1 + j]->s_vec;
        }
    } else {
        signal_setmultiout(&sp[1], 2);
        st.out[0] = sp[1]->s_vec;
        st.out[1] = sp[1]->s_vec + st.block;
    }
    dsp_add(perform, 2, x, static_cast<t_int>(st.block));
}

// ---------------------------------------------------------------- messages

std::string atomText(const t_atom& a) {
    if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%g", static_cast<double>(atom_getfloat(&a)));
    return buf;
}

// a path may arrive in several atoms when it has spaces
std::string joinText(int argc, const t_atom* argv) {
    std::string s;
    for (int i = 0; i < argc; ++i) s += (i ? " " : "") + atomText(argv[i]);
    return s;
}

void outputInfo(AmbBinaural* x) {
    State& st = x->st;
    if (st.ir_order == 0) loadImpulses(x, false);
    t_atom a;
    SETFLOAT(&a, st.ir_order);
    outlet_anything(st.info, gensym("order"), 1, &a);
    SETSYMBOL(&a, gensym(amb::normName(st.norm)));
    outlet_anything(st.info, gensym("norm"), 1, &a);
    SETFLOAT(&a, static_cast<t_float>(st.ir_data.frames()));
    outlet_anything(st.info, gensym("taps"), 1, &a);
    SETFLOAT(&a, static_cast<t_float>(st.ir_data.rate));
    outlet_anything(st.info, gensym("samplerate"), 1, &a);
    SETSYMBOL(&a, gensym(st.ir_path.empty() ? "none" : st.ir_path.c_str()));
    outlet_anything(st.info, gensym("irs"), 1, &a);
    SETSYMBOL(&a, gensym(st.eq.empty() ? "off" : st.eq.c_str()));
    outlet_anything(st.info, gensym("eq"), 1, &a);
}

// Returns false for an unknown selector. `live`: the object already exists (files are loaded at once)
bool handle(AmbBinaural* x, const std::string& m, int argc, const t_atom* argv, bool live) {
    State& st = x->st;
    const bool num = argc > 0 && argv[0].a_type == A_FLOAT;
    const float a0 = num ? atom_getfloat(const_cast<t_atom*>(&argv[0])) : 0.0f;
    if (m == "ord" || m == "order") {
        if (argc > 0 && atomText(argv[0]) == "auto") st.order_limit = -1;
        else if (num && a0 >= -1 && a0 <= kMaxBinauralOrder) st.order_limit = static_cast<int>(a0);
        else pd_error(x, "%s: usage: ord <auto|1..8>", kObj);
        if (live && st.ready) {
            const int before = st.ir_order;
            loadImpulses(x, false);
            if (st.ir_order != before) buildFilters(st, true);
        }
    } else if (m == "norm") {
        amb::Norm parsed;
        if (argc > 0 && amb::parseNorm(atomText(argv[0]).c_str(), parsed)) st.norm = parsed;
        else pd_error(x, "%s: usage: norm <sn3d|n3d|maxn>", kObj);
    } else if (m == "gain") {
        if (num && std::isfinite(a0)) st.gain = a0;
        else pd_error(x, "%s: usage: gain <linear>", kObj);
    } else if (m == "irs") {
        const std::string path = joinText(argc, argv);
        st.irs = path == "default" ? "" : path;
        if (live) {
            loadImpulses(x, true);
            buildFilters(st, true);
        }
    } else if (m == "eq") {
        const std::string path = joinText(argc, argv);
        st.eq = path == "off" || path == "0" ? "" : path;
        if (live) {
            loadEq(x);
            buildEq(st);
        }
    } else if (m == "info") {
        outputInfo(x);
    } else {
        return false;
    }
    return true;
}

void ambBinauralAnything(AmbBinaural* x, t_symbol* s, int argc, t_atom* argv) {
    if (s && !handle(x, s->s_name, argc, argv, true)) pd_error(x, "%s: no method for \"%s\"", kObj, s->s_name);
}

void ambBinauralPreset(AmbBinaural* x, t_symbol*, int argc, t_atom* argv) {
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
        auto data = [&](const char* selector, const t_atom& value) {
            t_atom a[2];
            SETSYMBOL(&a[0], gensym(selector));
            a[1] = value;
            if (receiver->s_thing) pd_typedmess(receiver->s_thing, gensym("data"), 2, a);
        };
        t_atom v;
        if (st.order_limit < 0) SETSYMBOL(&v, gensym("auto"));
        else SETFLOAT(&v, st.order_limit);
        data("ord", v);
        SETSYMBOL(&v, gensym(amb::normName(st.norm)));
        data("norm", v);
        SETFLOAT(&v, st.gain);
        data("gain", v);
        SETSYMBOL(&v, gensym(st.irs.empty() ? "default" : st.irs.c_str()));
        data("irs", v);
        SETSYMBOL(&v, gensym(st.eq.empty() ? "off" : st.eq.c_str()));
        data("eq", v);
    } else if (what == "set") {
        const std::string selector = atom_getsymbol(&argv[1])->s_name;
        // reloading the same files would be a waste at each recall
        if (selector == "irs" || selector == "eq") {
            const std::string path = joinText(argc - 2, argv + 2);
            const std::string current = selector == "irs" ? (st.irs.empty() ? "default" : st.irs)
                                                          : (st.eq.empty() ? "off" : st.eq);
            if (path == current) return;
        }
        ambBinauralAnything(x, atom_getsymbol(&argv[1]), argc - 2, argv + 2);
    }
}

// ---------------------------------------------------------------- lifecycle

bool isKey(const t_atom& a) { return a.a_type == A_SYMBOL && a.a_w.w_symbol->s_name[0] == '@'; }

void parseArgs(AmbBinaural* x, int argc, const t_atom* argv) {
    State& st = x->st;
    int i = 0;
    for (; i < argc && !isKey(argv[i]); ++i) {
        amb::Norm parsed;
        if (argv[i].a_type == A_FLOAT) handle(x, "ord", 1, &argv[i], false);
        else if (amb::parseNorm(atomText(argv[i]).c_str(), parsed)) st.norm = parsed;
        else pd_error(x, "%s: unknown argument \"%s\"", kObj, atomText(argv[i]).c_str());
    }
    std::string preset;
    while (i < argc) {
        const std::string key = atomText(argv[i]).substr(1);
        const int first = ++i;
        while (i < argc && !isKey(argv[i])) ++i;
        const int n = i - first;
        if (key == "split") {
            st.split_out = n == 0 || atom_getfloat(const_cast<t_atom*>(&argv[first])) != 0.0f;
        } else if (key == "presetname") {
            preset = joinText(n, argv + first);
        } else if (key == "info" || !handle(x, key, n, argv + first, false)) {
            pd_error(x, "%s: unknown attribute @%s", kObj, key.c_str());
        }
    }
    if (!preset.empty()) st.preset_name = gensym(preset.c_str());
}

// ---------------------------------------------------------------- the object

class BinauralBox : public gramsci::dec::Box<BinauralBox> {
public:
    static constexpr const char* kName = "gr.amb.binaural~";
    AmbBinaural core;

    void create(int argc, t_atom* argv) {
        State& st = core.st;
        st.canvas = canvas_getcurrent();
        st.sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
        amb::tables();
        parseArgs(&core, argc, argv);
        st.gain_cur = st.gain;
    }
    int signalOutletCount() const { return core.st.split_out ? 2 : 1; }
    int signalChannelCount() const { return 2; }
    void attach(t_outlet** out, int count, t_outlet* info) {
        core.st.signal_outlets.assign(out, out + count);
        core.st.info = info;
    }
    void dsp(t_signal** sp) { ambBinauralDsp(&core, sp); }
    void message(t_symbol* s, int argc, t_atom* argv) { ambBinauralAnything(&core, s, argc, argv); }
    void preset(t_symbol* s, int argc, t_atom* argv) { ambBinauralPreset(&core, s, argc, argv); }
    gramsci::Gate& gate() { return core.st.gate; }
    t_sample* const* outputs(int& count) const {
        count = core.st.out[0] ? 2 : 0;
        return core.st.out;
    }
    int blockSize() const { return core.st.block; }
    void summary(char* text, size_t size) const {
        if (core.st.ir_order > 0) std::snprintf(text, size, "ord %d", core.st.ir_order);
        else std::snprintf(text, size, "headphones");
    }
};

void registerAmbBinaural() {
    static bool done = false;
    if (done) return;
    done = true;
    BinauralBox::registerDecoder();
    amb_binaural_class = BinauralBox::pdClass();      // where the filters are looked for
}

}  // namespace

extern "C" void setup_gr0x2eamb0x2ebinaural_tilde(void) { registerAmbBinaural(); }
extern "C" void setup_gr0x2eamb0x2ebinaural0x7e(void) { registerAmbBinaural(); }
