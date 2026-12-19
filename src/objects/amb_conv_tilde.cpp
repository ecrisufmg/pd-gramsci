/**
 * @file amb_conv_tilde.cpp
 * @brief gr.spat.amb.conv~ (alias gr.amb.conv~) - format, order and weighting conversion of an Ambisonics bus
 *
 * One multichannel Ambisonics inlet, one multichannel outlet and a control outlet for info.
 *
 * Formats (@in, @out): ambix (ACN order, SN3D: the format of every gr.spat.amb object), n3d (ACN, N3D), maxn (ACN,
 * MaxN) and fuma (Furse-Malham: W X Y Z R S T U V K L M N O P Q order and MaxN weights, up to order 3).
 *
 * Order: the input order follows the number of channels. @ord <n> sets the order of the output and with it the
 * number of channels: higher channels of the input are dropped (truncate) and missing ones are filled with silence
 * (pad). `use <n>` keeps the channels but silences every degree above n (zero), at once and with a ramp, so the
 * width of the bus is not changed. `weights` applies a gain per degree on top: maxre or inphase smooth the field
 * when the order is reduced (applied for the order in use).
 *
 * Attributes: @in @out @ord <auto|0..8> @use <all|0..8> @weights <none|maxre|inphase> @gain <lin> @ramp <ms> @presetname.
 */

#include "m_pd.h"
#include "gr_amb.h"
#include "gr_amb_xform.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

namespace amb = gramsci::amb;

const char* const kObj = "gr.amb.conv~";

struct State {
    amb::Fmt in_fmt = amb::Fmt::AmbiX, out_fmt = amb::Fmt::AmbiX;
    int ord_out = -1;           // -1: the order of the input
    int use = -1;               // -1: every degree
    amb::OrderWeights weights = amb::OrderWeights::None;
    double gain = 1.0;
    double ramp_ms = 20.0;
    t_symbol* preset_name = nullptr;

    double sr = 48000.0;
    int block = 0, nin = 0, nout = 0, order_in = 0, order_out = 0, dsp_nout = 0;
    bool ready = false, dirty = true;
    std::vector<int> src;                       // input channel of each output channel, -1 for silence
    std::vector<float> g_old, g_new;
    amb::Ramp mix;
    const t_sample* in = nullptr;
    t_sample* out = nullptr;
    std::vector<float> scratch;
    t_outlet* info = nullptr;
};

struct Header {
    t_object obj;
    t_float dummy_f;
};

struct AmbConv {
    Header head;
    State st;
};

t_class* amb_conv_class = nullptr;

int inputOrder(const State& st) {
    return std::min({amb::orderFromChannels(std::max(1, st.nin)), amb::fmtMaxOrder(st.in_fmt), amb::kMaxOrder});
}

int outputOrder(const State& st) {
    const int o = st.ord_out >= 0 ? st.ord_out : inputOrder(st);
    return std::clamp(o, 0, std::min(amb::fmtMaxOrder(st.out_fmt), amb::kMaxOrder));
}

// Source channels, gains and sizes for the current settings
void layout(State& st, std::vector<float>& gains) {
    st.order_in = inputOrder(st);
    st.order_out = outputOrder(st);
    st.nout = amb::channelsForOrder(st.order_out);
    const int present = std::min(st.order_in, st.order_out);
    const int used = st.use >= 0 ? std::min(st.use, present) : present;
    st.src.assign(static_cast<size_t>(st.nout), -1);
    gains.assign(static_cast<size_t>(st.nout), 0.0f);
    for (int jo = 0; jo < st.nout; ++jo) {
        const int acn = amb::fmtChannelToAcn(st.out_fmt, jo);
        if (acn < 0) continue;
        const int l = amb::isqrtInt(acn);
        if (l > present) continue;
        const int ji = amb::fmtAcnToChannel(st.in_fmt, acn);
        if (ji < 0 || ji >= st.nin) continue;
        st.src[static_cast<size_t>(jo)] = ji;
        if (l > used) continue;                 // kept as a source: the gain fades to zero
        gains[static_cast<size_t>(jo)] = static_cast<float>(
            st.gain * amb::orderWeight(st.weights, used, l) * amb::fmtFromSN3D(st.out_fmt, acn) / amb::fmtFromSN3D(st.in_fmt, acn));
    }
}

// Starts a ramp from the gains in effect now to the new ones
void refresh(AmbConv* x, bool immediate) {
    State& st = x->st;
    std::vector<float> fresh;
    const int before = st.nout;
    layout(st, fresh);
    const bool resized = st.g_new.size() != fresh.size() || before != st.nout;
    if (immediate || resized || st.ramp_ms <= 0.0) {
        st.g_old = st.g_new = fresh;
        st.mix.set(1.0);
    } else {
        const double m = st.mix.cur;
        for (size_t i = 0; i < fresh.size(); ++i) st.g_old[i] = st.g_old[i] + (st.g_new[i] - st.g_old[i]) * static_cast<float>(m);
        st.g_new = fresh;
        st.mix.set(0.0);
        st.mix.to(1.0, st.ramp_ms, st.sr);
    }
    st.dirty = false;
    if (st.dsp_nout > 0 && st.nout != st.dsp_nout) canvas_update_dsp();
}

// ---------------------------------------------------------------- DSP

t_int* perform(t_int* w) {
    AmbConv* x = reinterpret_cast<AmbConv*>(w[1]);
    State& st = x->st;
    const int n = static_cast<int>(w[2]);
    if (!st.ready || n != st.block || st.nout != st.dsp_nout) {
        if (st.out) std::memset(st.out, 0, static_cast<size_t>(st.dsp_nout) * n * sizeof(t_sample));
        return w + 3;
    }
    std::memcpy(st.scratch.data(), st.in, static_cast<size_t>(st.nin) * n * sizeof(t_sample));
    const double m0 = st.mix.cur, m1 = st.mix.at(n);
    for (int jo = 0; jo < st.nout; ++jo) {
        t_sample* o = st.out + static_cast<size_t>(jo) * n;
        const int ji = st.src[static_cast<size_t>(jo)];
        const float a = st.g_old[static_cast<size_t>(jo)], b = st.g_new[static_cast<size_t>(jo)];
        if (ji < 0 || (a == 0.0f && b == 0.0f)) {
            std::memset(o, 0, static_cast<size_t>(n) * sizeof(t_sample));
            continue;
        }
        const float* s = st.scratch.data() + static_cast<size_t>(ji) * n;
        const float g0 = a + (b - a) * static_cast<float>(m0), g1 = a + (b - a) * static_cast<float>(m1);
        const float step = (g1 - g0) / static_cast<float>(n);
        float g = g0;
        for (int i = 0; i < n; ++i) {
            g += step;
            o[i] = s[i] * g;
        }
    }
    st.mix.advance(n);
    return w + 3;
}

void ambConvDsp(AmbConv* x, t_signal** sp) {
    State& st = x->st;
    st.sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
    st.block = sp[0]->s_n;
    st.nin = std::max(1, static_cast<int>(sp[0]->s_nchans));
    st.in = sp[0]->s_vec;
    st.dsp_nout = 0;
    refresh(x, true);
    st.dsp_nout = st.nout;
    signal_setmultiout(&sp[1], st.nout);
    st.out = sp[1]->s_vec;
    st.scratch.assign(static_cast<size_t>(st.nin) * st.block, 0.0f);
    st.ready = st.block > 0;
    dsp_add(perform, 2, x, static_cast<t_int>(st.block));
}

// ---------------------------------------------------------------- messages

void outputInfo(AmbConv* x) {
    State& st = x->st;
    t_atom a[2];
    SETSYMBOL(&a[0], gensym(amb::fmtName(st.in_fmt)));
    outlet_anything(st.info, gensym("in"), 1, a);
    SETSYMBOL(&a[0], gensym(amb::fmtName(st.out_fmt)));
    outlet_anything(st.info, gensym("out"), 1, a);
    SETFLOAT(&a[0], static_cast<t_float>(st.order_in));
    outlet_anything(st.info, gensym("inorder"), 1, a);
    SETFLOAT(&a[0], static_cast<t_float>(st.order_out));
    outlet_anything(st.info, gensym("outorder"), 1, a);
    SETFLOAT(&a[0], static_cast<t_float>(st.nout));
    outlet_anything(st.info, gensym("channels"), 1, a);
    SETFLOAT(&a[0], static_cast<t_float>(st.use < 0 ? st.order_out : std::min(st.use, st.order_out)));
    outlet_anything(st.info, gensym("use"), 1, a);
    SETSYMBOL(&a[0], gensym(amb::weightsName(st.weights)));
    outlet_anything(st.info, gensym("weights"), 1, a);
}

bool handle(AmbConv* x, const std::string& m, int argc, const t_atom* argv) {
    State& st = x->st;
    auto bad = [&](const char* usage) { pd_error(x, "%s: usage: %s", kObj, usage); };
    const bool n0 = amb::isNum(argc, argv, 0) && std::isfinite(amb::num(argv, 0));
    if (m == "in" || m == "out") {
        amb::Fmt f;
        if (argc > 0 && amb::parseFmt(amb::atomText(argv[0]), f)) (m == "in" ? st.in_fmt : st.out_fmt) = f;
        else bad("in|out <ambix|n3d|maxn|fuma>");
    } else if (m == "ord" || m == "order") {
        if (argc > 0 && amb::atomText(argv[0]) == "auto") st.ord_out = -1;
        else if (n0 && amb::num(argv, 0) >= -1 && amb::num(argv, 0) <= amb::kMaxOrder) st.ord_out = static_cast<int>(amb::num(argv, 0));
        else bad("ord <auto|0..8>");
    } else if (m == "use") {
        if (argc > 0 && (amb::atomText(argv[0]) == "all" || amb::atomText(argv[0]) == "auto")) st.use = -1;
        else if (n0 && amb::num(argv, 0) >= -1 && amb::num(argv, 0) <= amb::kMaxOrder) st.use = static_cast<int>(amb::num(argv, 0));
        else bad("use <all|0..8>");
    } else if (m == "weights") {
        amb::OrderWeights w;
        if (argc > 0 && amb::parseWeights(amb::atomText(argv[0]), w)) st.weights = w;
        else bad("weights <none|maxre|inphase>");
    } else if (m == "gain") {
        if (n0) st.gain = amb::num(argv, 0);
        else bad("gain <linear>");
    } else if (m == "ramp") {
        if (n0) st.ramp_ms = std::max(0.0f, amb::num(argv, 0));
        else bad("ramp <ms>");
    } else if (m == "info") {
        if (!st.ready) { std::vector<float> g; layout(st, g); }
        outputInfo(x);
        return true;
    } else {
        return false;
    }
    if (st.ready) refresh(x, false);
    return true;
}

void ambConvAnything(AmbConv* x, t_symbol* s, int argc, t_atom* argv) {
    if (s && !handle(x, s->s_name, argc, argv)) pd_error(x, "%s: no method for \"%s\"", kObj, s->s_name);
}

void ambConvPreset(AmbConv* x, t_symbol*, int argc, t_atom* argv) {
    State& st = x->st;
    amb::presetMessage(
        st.preset_name, argc, argv,
        [&](std::vector<amb::Msg>& out) {
            out.push_back(amb::Msg("ramp").f(static_cast<float>(st.ramp_ms)));
            out.push_back(amb::Msg("in").s(amb::fmtName(st.in_fmt)));
            out.push_back(amb::Msg("out").s(amb::fmtName(st.out_fmt)));
            out.push_back(st.ord_out < 0 ? amb::Msg("ord").s("auto") : amb::Msg("ord").f(static_cast<float>(st.ord_out)));
            out.push_back(st.use < 0 ? amb::Msg("use").s("all") : amb::Msg("use").f(static_cast<float>(st.use)));
            out.push_back(amb::Msg("weights").s(amb::weightsName(st.weights)));
            out.push_back(amb::Msg("gain").f(static_cast<float>(st.gain)));
        },
        [&](t_symbol* sel, int n, t_atom* a) { ambConvAnything(x, sel, n, a); });
}

// ---------------------------------------------------------------- lifecycle

void parseArgs(AmbConv* x, int argc, const t_atom* argv) {
    State& st = x->st;
    int i = 0;
    // positional: [in [out]]
    for (int k = 0; i < argc && !amb::isKey(argv[i]) && k < 2; ++i, ++k) {
        amb::Fmt f;
        if (amb::parseFmt(amb::atomText(argv[i]), f)) (k == 0 ? st.in_fmt : st.out_fmt) = f;
        else pd_error(x, "%s: unknown format \"%s\"", kObj, amb::atomText(argv[i]).c_str());
    }
    std::string preset;
    while (i < argc) {
        const std::string key = amb::atomText(argv[i]).substr(1);
        const int first = ++i;
        while (i < argc && !amb::isKey(argv[i])) ++i;
        const int n = i - first;
        if (key == "presetname") {
            if (n > 0) preset = amb::atomText(argv[first]);
        } else if (key == "info" || !handle(x, key, n, argv + first)) {
            pd_error(x, "%s: unknown attribute @%s", kObj, key.c_str());
        }
    }
    if (!preset.empty()) st.preset_name = gensym(preset.c_str());
}

void* ambConvNew(t_symbol*, int argc, t_atom* argv) {
    AmbConv* x = reinterpret_cast<AmbConv*>(pd_new(amb_conv_class));
    x->head.dummy_f = 0.0f;
    new (&x->st) State();
    State& st = x->st;
    st.sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
    amb::tables();
    parseArgs(x, argc, argv);
    outlet_new(&x->head.obj, &s_signal);
    st.info = outlet_new(&x->head.obj, nullptr);
    return x;
}

void ambConvFree(AmbConv* x) { x->st.~State(); }

void registerAmbConv() {
    static bool done = false;
    if (done) return;
    done = true;
    amb_conv_class = class_new(gensym("gr.amb.conv~"),
                               reinterpret_cast<t_newmethod>(reinterpret_cast<void*>(ambConvNew)),
                               reinterpret_cast<t_method>(ambConvFree), sizeof(AmbConv),
                               CLASS_DEFAULT | CLASS_MULTICHANNEL, A_GIMME, 0);
    CLASS_MAINSIGNALIN(amb_conv_class, Header, dummy_f);
    class_addmethod(amb_conv_class, reinterpret_cast<t_method>(ambConvDsp), gensym("dsp"), A_CANT, 0);
    class_addanything(amb_conv_class, reinterpret_cast<t_method>(ambConvAnything));
    class_addmethod(amb_conv_class, reinterpret_cast<t_method>(ambConvPreset), gensym("gr-preset"), A_GIMME, 0);
    class_sethelpsymbol(amb_conv_class, gensym("gr.amb.conv~"));
}

}  // namespace

extern "C" void setup_gr0x2eamb0x2econv_tilde(void) { registerAmbConv(); }
extern "C" void setup_gr0x2eamb0x2econv0x7e(void) { registerAmbConv(); }
