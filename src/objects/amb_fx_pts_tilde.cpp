/**
 * @file amb_fx_pts_tilde.cpp
 * @brief gr.spat.amb.toFX~ / gr.spat.amb.fromFX~ (aliases gr.amb.toFX~ / gr.amb.fromFX~): Ambisonics <-> plain signals
 *
 * toFX~ turns an Ambisonics bus of order N ((N+1)^2 channels) into P ordinary signals (the feeds of P points spread
 * over the sphere); fromFX~ turns them back. It generalizes the first order B-format <-> A-format conversion (the
 * four tetrahedron feeds) to any order. The two matrices are exact inverses of each other (up to float rounding),
 * so with nothing in between the bus comes back unchanged. Nonlinear effects (distortion, compressors, gates) and
 * per-channel effects applied to the feeds change the sound but disturb the localization far less than the same
 * effect on the ACN channels, where W, X, Y, Z... carry the direction as ratios between channels.
 *
 * Both objects share this file (GR_PTS_KIND = 0 toFX~, 1 fromFX~). No graphical interface, hence no property panel.
 *
 * Attributes: @ord <auto|0..8> @norm <sn3d|n3d|maxn> @pts <auto|n> @layout <auto|tetra|opt|fib> @presetname.
 * Messages: info, points, dump.
 */

#include "m_pd.h"
#include "gr_amb.h"
#include "gr_amb_xform.h"
#include "gr_amb_pts.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#ifndef GR_PTS_KIND
#define GR_PTS_KIND 0
#endif

namespace {

namespace amb = gramsci::amb;

constexpr bool kTo = GR_PTS_KIND == 0;
const char* const kObj = kTo ? "gr.amb.tofx~" : "gr.amb.fromfx~";

struct State {
    amb::Norm norm = amb::Norm::SN3D;
    int ord = -1;                           // -1: from the number of input channels
    int pts = 0;                            // 0: automatic
    amb::PtsLayout layout = amb::PtsLayout::Auto;
    t_symbol* preset_name = nullptr;

    int nin = 1, nout = 1, block = 0, dsp_nout = 0, cols = 1, rows = 1;
    bool ready = false;
    amb::PtsMatrices mat;
    const float* m = nullptr;               // rows x cols, row-major (enc for toFX~, dec for fromFX~)
    const t_sample* in = nullptr;
    t_sample* out = nullptr;
    std::vector<float> scratch;
    t_outlet* info = nullptr;
};

struct Header {
    t_object obj;
    t_float dummy_f;
};

struct Obj {
    Header head;
    State st;
};

t_class* g_class = nullptr;

// Rebuilds the matrices for the current settings and input width
void refresh(Obj* x) {
    State& st = x->st;
    const int nin = std::max(1, st.nin);
    const int order = std::clamp(st.ord >= 0 ? st.ord : amb::orderFromChannels(nin), 0, amb::kMaxOrder);
    const int K = amb::channelsForOrder(order);
    int count = st.pts;
    if (count <= 0) count = kTo ? K : std::max(K, nin);
    count = std::clamp(count, K, amb::ptsMax());
    st.mat = amb::buildPts(order, count, st.layout, st.norm);
    if (!st.mat.ok) {
        st.mat = amb::buildPts(0, 1, amb::PtsLayout::Auto, st.norm);
        pd_error(x, "%s: cannot build the matrices for order %d", kObj, order);
    }
    st.rows = kTo ? st.mat.P : st.mat.K;
    st.cols = kTo ? st.mat.K : st.mat.P;
    st.m = kTo ? st.mat.enc.data() : st.mat.dec.data();
    st.nout = st.rows;
    if (st.dsp_nout > 0 && st.nout != st.dsp_nout) canvas_update_dsp();
}

// ---------------------------------------------------------------- DSP

t_int* perform(t_int* w) {
    Obj* x = reinterpret_cast<Obj*>(w[1]);
    State& st = x->st;
    const int n = static_cast<int>(w[2]);
    if (!st.ready || n != st.block || st.nout != st.dsp_nout) {
        if (st.out) std::memset(st.out, 0, static_cast<size_t>(st.dsp_nout) * n * sizeof(t_sample));
        return w + 3;
    }
    const int nu = std::min(st.nin, st.cols);
    std::memcpy(st.scratch.data(), st.in, static_cast<size_t>(nu) * n * sizeof(t_sample));
    for (int j = 0; j < st.rows; ++j) {
        t_sample* o = st.out + static_cast<size_t>(j) * n;
        const float* row = st.m + static_cast<size_t>(j) * st.cols;
        std::memset(o, 0, static_cast<size_t>(n) * sizeof(t_sample));
        for (int i = 0; i < nu; ++i) {
            const float g = row[i];
            if (g == 0.0f) continue;
            const float* s = st.scratch.data() + static_cast<size_t>(i) * n;
            for (int k = 0; k < n; ++k) o[k] += g * s[k];
        }
    }
    return w + 3;
}

void dsp(Obj* x, t_signal** sp) {
    State& st = x->st;
    st.block = sp[0]->s_n;
    st.nin = std::max(1, static_cast<int>(sp[0]->s_nchans));
    st.in = sp[0]->s_vec;
    st.dsp_nout = 0;
    refresh(x);
    st.dsp_nout = st.nout;
    signal_setmultiout(&sp[1], st.nout);
    st.out = sp[1]->s_vec;
    st.scratch.assign(static_cast<size_t>(std::max(st.nin, st.cols)) * st.block, 0.0f);
    st.ready = st.block > 0;
    dsp_add(perform, 2, x, static_cast<t_int>(st.block));
}

// ---------------------------------------------------------------- messages

std::string text(const t_atom& a) {
    if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%g", static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a))));
    return buf;
}

bool isKey(const t_atom& a) { return a.a_type == A_SYMBOL && a.a_w.w_symbol->s_name[0] == '@'; }

void sendFloat(Obj* x, const char* sel, double v) {
    t_atom a;
    SETFLOAT(&a, static_cast<t_float>(v));
    outlet_anything(x->st.info, gensym(sel), 1, &a);
}

void sendSym(Obj* x, const char* sel, const char* v) {
    t_atom a;
    SETSYMBOL(&a, gensym(v));
    outlet_anything(x->st.info, gensym(sel), 1, &a);
}

void outputInfo(Obj* x) {
    State& st = x->st;
    if (!st.ready) refresh(x);
    sendSym(x, "norm", amb::normName(st.norm));
    sendFloat(x, "order", st.mat.order);
    sendFloat(x, "points", st.mat.P);
    sendSym(x, "layout", amb::ptsLayoutName(st.mat.layout));
    sendFloat(x, "channels", st.nout);
    sendFloat(x, "cond", st.mat.cond);
}

void outputPoints(Obj* x) {
    State& st = x->st;
    if (!st.ready) refresh(x);
    for (int p = 0; p < st.mat.P; ++p) {
        double az, el;
        amb::pointAngles(st.mat.pts[static_cast<size_t>(p)], az, el);
        t_atom a[3];
        SETFLOAT(&a[0], p);
        SETFLOAT(&a[1], static_cast<t_float>(az));
        SETFLOAT(&a[2], static_cast<t_float>(el));
        outlet_anything(st.info, gensym("point"), 3, a);
    }
}

// "enc <row> v..." / "dec <row> v..." : the rows of both matrices (for checks and for patches that need them)
void outputDump(Obj* x) {
    State& st = x->st;
    if (!st.ready) refresh(x);
    auto rows = [&](const char* sel, const std::vector<float>& m, int r, int c) {
        std::vector<t_atom> a(static_cast<size_t>(c) + 1);
        for (int j = 0; j < r; ++j) {
            SETFLOAT(&a[0], j);
            for (int i = 0; i < c; ++i) SETFLOAT(&a[static_cast<size_t>(i) + 1], m[static_cast<size_t>(j) * c + i]);
            outlet_anything(st.info, gensym(sel), c + 1, a.data());
        }
    };
    rows("enc", st.mat.enc, st.mat.P, st.mat.K);
    rows("dec", st.mat.dec, st.mat.K, st.mat.P);
}

bool handle(Obj* x, const std::string& m, int argc, const t_atom* argv) {
    State& st = x->st;
    auto bad = [&](const char* usage) { pd_error(x, "%s: usage: %s", kObj, usage); };
    const bool n0 = argc > 0 && argv[0].a_type == A_FLOAT && std::isfinite(atom_getfloat(const_cast<t_atom*>(&argv[0])));
    const double v0 = n0 ? atom_getfloat(const_cast<t_atom*>(&argv[0])) : 0.0;
    if (m == "ord" || m == "order") {
        if (argc > 0 && text(argv[0]) == "auto") st.ord = -1;
        else if (n0 && v0 >= -1 && v0 <= amb::kMaxOrder) st.ord = static_cast<int>(v0);
        else bad("ord <auto|0..8>");
    } else if (m == "norm") {
        amb::Norm nm;
        if (argc > 0 && amb::parseNorm(text(argv[0]).c_str(), nm)) st.norm = nm;
        else bad("norm <sn3d|n3d|maxn>");
    } else if (m == "pts" || m == "points") {
        if (argc == 0 && m == "points") { outputPoints(x); return true; }
        if (argc > 0 && text(argv[0]) == "auto") st.pts = 0;
        else if (n0 && v0 >= 0 && v0 <= amb::ptsMax()) st.pts = static_cast<int>(v0);
        else bad("pts <auto|n>");
    } else if (m == "layout") {
        amb::PtsLayout l;
        if (argc > 0 && amb::parsePtsLayout(text(argv[0]), l)) st.layout = l;
        else bad("layout <auto|tetra|opt|fib>");
    } else if (m == "info") {
        outputInfo(x);
        return true;
    } else if (m == "dump") {
        outputDump(x);
        return true;
    } else {
        return false;
    }
    refresh(x);
    return true;
}

void anything(Obj* x, t_symbol* s, int argc, t_atom* argv) {
    if (s && !handle(x, s->s_name, argc, argv)) pd_error(x, "%s: no method for \"%s\"", kObj, s->s_name);
}

void preset(Obj* x, t_symbol*, int argc, t_atom* argv) {
    State& st = x->st;
    amb::presetMessage(
        st.preset_name, argc, argv,
        [&](std::vector<amb::Msg>& out) {
            out.push_back(st.ord < 0 ? amb::Msg("ord").s("auto") : amb::Msg("ord").f(static_cast<float>(st.ord)));
            out.push_back(amb::Msg("norm").s(amb::normName(st.norm)));
            out.push_back(st.pts <= 0 ? amb::Msg("pts").s("auto") : amb::Msg("pts").f(static_cast<float>(st.pts)));
            out.push_back(amb::Msg("layout").s(amb::ptsLayoutName(st.layout)));
        },
        [&](t_symbol* sel, int n, t_atom* a) { anything(x, sel, n, a); });
}

// ---------------------------------------------------------------- lifecycle

void* create(t_symbol*, int argc, t_atom* argv) {
    Obj* x = reinterpret_cast<Obj*>(pd_new(g_class));
    x->head.dummy_f = 0.0f;
    new (&x->st) State();
    State& st = x->st;
    amb::tables();
    int i = 0;
    std::string presetName;
    while (i < argc) {
        if (!isKey(argv[i])) {
            pd_error(x, "%s: unexpected argument \"%s\" (use @ord, @norm, @pts, @layout)", kObj, text(argv[i]).c_str());
            ++i;
            continue;
        }
        const std::string key = text(argv[i]).substr(1);
        const int first = ++i;
        while (i < argc && !isKey(argv[i])) ++i;
        if (key == "presetname") {
            if (i > first) presetName = text(argv[first]);
        } else if (key == "info" || !handle(x, key, i - first, argv + first)) {
            pd_error(x, "%s: unknown attribute @%s", kObj, key.c_str());
        }
    }
    if (!presetName.empty()) st.preset_name = gensym(presetName.c_str());
    outlet_new(&x->head.obj, &s_signal);
    st.info = outlet_new(&x->head.obj, nullptr);
    return x;
}

void destroy(Obj* x) { x->st.~State(); }

void registerClass() {
    static bool done = false;
    if (done) return;
    done = true;
    g_class = class_new(gensym(kTo ? "gr.amb.tofx~" : "gr.amb.fromfx~"),
                        reinterpret_cast<t_newmethod>(reinterpret_cast<void*>(create)),
                        reinterpret_cast<t_method>(destroy), sizeof(Obj), CLASS_DEFAULT | CLASS_MULTICHANNEL, A_GIMME, 0);
    CLASS_MAINSIGNALIN(g_class, Header, dummy_f);
    class_addmethod(g_class, reinterpret_cast<t_method>(dsp), gensym("dsp"), A_CANT, 0);
    class_addanything(g_class, reinterpret_cast<t_method>(anything));
    class_addmethod(g_class, reinterpret_cast<t_method>(preset), gensym("gr-preset"), A_GIMME, 0);
    class_sethelpsymbol(g_class, gensym(kTo ? "gr.amb.tofx~" : "gr.amb.fromfx~"));
}

}  // namespace

#if GR_PTS_KIND == 0
extern "C" void setup_gr0x2eamb0x2etofx_tilde(void) { registerClass(); }
extern "C" void setup_gr0x2eamb0x2etofx0x7e(void) { registerClass(); }
#else
extern "C" void setup_gr0x2eamb0x2efromfx_tilde(void) { registerClass(); }
extern "C" void setup_gr0x2eamb0x2efromfx0x7e(void) { registerClass(); }
#endif
