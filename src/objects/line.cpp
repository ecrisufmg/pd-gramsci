/**
 * @file line.cpp
 * @brief gr.line / gr.line~ - ramp generators with easing curves (no graphical interface)
 *
 * Shares the easing engine (gr_easing.h) with gr.slider, gr.rslider and gr.numbox:
 * linear, hann, sine/quad/cubic/quart/quint/expo/circ (-in, -out, -inout),
 * back-in/back-out, elastic-out, bounce-in/bounce-out, or any numeric power curve.
 *
 * Arguments: [initial_value [grain_ms]]
 * Attributes: @value @grain/@linegrain @easing/@curve @ms/@linems
 */

#include "m_pd.h"
#include "gr_easing.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

t_class* line_class = nullptr;
t_class* line_tilde_class = nullptr;

inline std::string atomToStr(const t_atom& a) {
    if (a.a_type == A_SYMBOL && a.a_w.w_symbol) return a.a_w.w_symbol->s_name;
    if (a.a_type == A_FLOAT) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", static_cast<double>(atom_getfloat(&a)));
        return buf;
    }
    return {};
}

inline std::string joinAtoms(int argc, const t_atom* argv) {
    std::string out;
    for (int i = 0; i < argc; ++i) {
        std::string s = atomToStr(argv[i]);
        if (s.empty()) continue;
        if (!out.empty()) out += ' ';
        out += s;
    }
    return out;
}

inline std::string cleanEasing(const std::string& s) {
    return (s.empty() || s == "line") ? "linear" : s;
}

struct CommonConfig {
    float init_val = 0.0f;
    float grain_ms = 20.0f;
    float default_ms = 0.0f;
    std::string default_easing = "linear";
};

inline void parseArgs(int argc, t_atom* argv, CommonConfig& cfg) {
    int pos = 0;
    for (int i = 0; i < argc; ++i) {
        if (argv[i].a_type == A_SYMBOL && argv[i].a_w.w_symbol && argv[i].a_w.w_symbol->s_name[0] == '@') {
            std::string key = argv[i].a_w.w_symbol->s_name + 1;
            if (key == "value" || key == "val") {
                if (i + 1 < argc && argv[i + 1].a_type == A_FLOAT) cfg.init_val = atom_getfloat(&argv[++i]);
            } else if (key == "grain" || key == "linegrain") {
                if (i + 1 < argc && argv[i + 1].a_type == A_FLOAT) cfg.grain_ms = std::max(1.0f, atom_getfloat(&argv[++i]));
            } else if (key == "ms" || key == "linems") {
                if (i + 1 < argc && argv[i + 1].a_type == A_FLOAT) cfg.default_ms = std::max(0.0f, atom_getfloat(&argv[++i]));
            } else if (key == "easing" || key == "curve") {
                std::string e;
                while (i + 1 < argc) {
                    if (argv[i + 1].a_type == A_SYMBOL && argv[i + 1].a_w.w_symbol && argv[i + 1].a_w.w_symbol->s_name[0] == '@')
                        break;
                    if (!e.empty()) e += ' ';
                    e += atomToStr(argv[++i]);
                }
                cfg.default_easing = cleanEasing(e);
            }
            continue;
        }
        if (argv[i].a_type == A_FLOAT) {
            if (pos == 0) cfg.init_val = atom_getfloat(&argv[i]);
            else if (pos == 1) cfg.grain_ms = std::max(1.0f, atom_getfloat(&argv[i]));
            ++pos;
        } else if (argv[i].a_type == A_SYMBOL && pos == 2) {
            cfg.default_easing = cleanEasing(atomToStr(argv[i]));
            ++pos;
        }
    }
}

// ============================================================================
// gr.line (control rate)
// ============================================================================
struct GrLine {
    t_object obj;
    t_outlet* out_val = nullptr;
    t_outlet* out_done = nullptr;
    t_clock* clk = nullptr;

    t_float next_ms = 0.0f;
    float current = 0.0f;
    float start_val = 0.0f;
    float target_val = 0.0f;
    double start_time = 0.0;
    double duration_ms = 0.0;
    float grain_ms = 20.0f;
    float default_ms = 0.0f;
    bool active = false;

    std::string* default_easing = nullptr;
    std::string* active_easing = nullptr;
    float p1 = 0.0f;
    float p2 = 0.0f;
};

void lineTick(GrLine* x) {
    if (!x->active) return;
    const double elapsed = clock_gettimesince(x->start_time);
    const double t = (x->duration_ms > 0.0) ? std::clamp(elapsed / x->duration_ms, 0.0, 1.0) : 1.0;
    const float k = gramsci::Easing::evaluate(static_cast<float>(t), *x->active_easing, x->p1, x->p2);
    x->current = x->start_val + (x->target_val - x->start_val) * k;
    outlet_float(x->out_val, x->current);
    if (t >= 1.0) {
        x->active = false;
        outlet_bang(x->out_done);
    } else {
        clock_delay(x->clk, x->grain_ms);
    }
}

void lineStart(GrLine* x, float target, float ms, const std::string& easing, float p1, float p2) {
    clock_unset(x->clk);
    if (ms <= 0.0f) {
        x->active = false;
        x->current = target;
        outlet_float(x->out_val, x->current);
        return;
    }
    x->start_val = x->current;
    x->target_val = target;
    x->duration_ms = ms;
    x->start_time = clock_getlogicaltime();
    *x->active_easing = cleanEasing(easing);
    x->p1 = p1;
    x->p2 = p2;
    x->active = true;
    clock_delay(x->clk, 0.0);
}

void* lineNew(t_symbol*, int argc, t_atom* argv) {
    auto* x = reinterpret_cast<GrLine*>(pd_new(line_class));
    CommonConfig cfg;
    parseArgs(argc, argv, cfg);
    x->current = cfg.init_val;
    x->grain_ms = cfg.grain_ms;
    x->default_ms = cfg.default_ms;
    x->next_ms = 0.0f;
    x->default_easing = new std::string(cfg.default_easing);
    x->active_easing = new std::string(cfg.default_easing);
    x->clk = clock_new(x, reinterpret_cast<t_method>(lineTick));
    floatinlet_new(&x->obj, &x->next_ms);
    x->out_val = outlet_new(&x->obj, &s_float);
    x->out_done = outlet_new(&x->obj, &s_bang);
    return x;
}

void lineFree(GrLine* x) {
    if (x->clk) clock_free(x->clk);
    delete x->default_easing;
    delete x->active_easing;
}

void lineBang(GrLine* x) {
    outlet_float(x->out_val, x->current);
}

void lineFloat(GrLine* x, t_floatarg f) {
    float ms = (x->next_ms > 0.0f) ? x->next_ms : x->default_ms;
    x->next_ms = 0.0f;
    lineStart(x, f, ms, *x->default_easing, 0.0f, 0.0f);
}

void lineList(GrLine* x, t_symbol*, int argc, t_atom* argv) {
    if (argc < 1 || argv[0].a_type != A_FLOAT) return;
    float target = atom_getfloat(&argv[0]);
    float ms = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(&argv[1])
             : ((x->next_ms > 0.0f) ? x->next_ms : x->default_ms);
    x->next_ms = 0.0f;
    std::string e = (argc >= 3) ? cleanEasing(atomToStr(argv[2])) : *x->default_easing;
    float p1 = (argc >= 4 && argv[3].a_type == A_FLOAT) ? atom_getfloat(&argv[3]) : 0.0f;
    float p2 = (argc >= 5 && argv[4].a_type == A_FLOAT) ? atom_getfloat(&argv[4]) : 0.0f;
    lineStart(x, target, ms, e, p1, p2);
}

void lineSet(GrLine* x, t_floatarg f) {
    clock_unset(x->clk);
    x->active = false;
    x->current = f;
    x->next_ms = 0.0f;
}

void lineStop(GrLine* x) {
    clock_unset(x->clk);
    x->active = false;
}

void lineAnything(GrLine* x, t_symbol* s, int argc, t_atom* argv) {
    const std::string sel = s ? s->s_name : "";
    if (sel == "easing" || sel == "curve") {
        if (argc >= 1) *x->default_easing = cleanEasing(joinAtoms(argc, argv));
    } else if (sel == "grain" || sel == "linegrain") {
        if (argc >= 1 && argv[0].a_type == A_FLOAT) x->grain_ms = std::max(1.0f, atom_getfloat(&argv[0]));
    } else if (sel == "ms" || sel == "linems") {
        if (argc >= 1 && argv[0].a_type == A_FLOAT) x->default_ms = std::max(0.0f, atom_getfloat(&argv[0]));
    } else if (sel == "set" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        lineSet(x, atom_getfloat(&argv[0]));
    } else if (sel == "stop") {
        lineStop(x);
    } else {
        pd_error(x, "gr.line: unknown message '%s'", sel.c_str());
    }
}

// ============================================================================
// gr.line~ (audio rate)
// ============================================================================
struct GrLineTilde {
    t_object obj;
    t_outlet* out_sig = nullptr;
    t_outlet* out_done = nullptr;
    t_clock* done_clk = nullptr;

    t_float next_ms = 0.0f;
    double sr = 44100.0;
    double current = 0.0;
    double start_val = 0.0;
    double target_val = 0.0;
    double total_samples = 0.0;
    double elapsed_samples = 0.0;
    float default_ms = 0.0f;
    bool active = false;

    std::string* default_easing = nullptr;
    std::string* active_easing = nullptr;
    float p1 = 0.0f;
    float p2 = 0.0f;
};

void lineTildeDoneTick(GrLineTilde* x) {
    outlet_bang(x->out_done);
}

void lineTildeStart(GrLineTilde* x, float target, float ms, const std::string& easing, float p1, float p2) {
    if (ms <= 0.0f) {
        x->active = false;
        x->current = target;
        x->target_val = target;
        return;
    }
    x->start_val = x->current;
    x->target_val = target;
    x->total_samples = std::max(1.0, static_cast<double>(ms) * 0.001 * x->sr);
    x->elapsed_samples = 0.0;
    *x->active_easing = cleanEasing(easing);
    x->p1 = p1;
    x->p2 = p2;
    x->active = true;
}

void* lineTildeNew(t_symbol*, int argc, t_atom* argv) {
    auto* x = reinterpret_cast<GrLineTilde*>(pd_new(line_tilde_class));
    CommonConfig cfg;
    parseArgs(argc, argv, cfg);
    x->current = cfg.init_val;
    x->target_val = cfg.init_val;
    x->default_ms = cfg.default_ms;
    x->next_ms = 0.0f;
    x->default_easing = new std::string(cfg.default_easing);
    x->active_easing = new std::string(cfg.default_easing);
    x->done_clk = clock_new(x, reinterpret_cast<t_method>(lineTildeDoneTick));
    floatinlet_new(&x->obj, &x->next_ms);
    x->out_sig = outlet_new(&x->obj, &s_signal);
    x->out_done = outlet_new(&x->obj, &s_bang);
    return x;
}

void lineTildeFree(GrLineTilde* x) {
    if (x->done_clk) clock_free(x->done_clk);
    delete x->default_easing;
    delete x->active_easing;
}

void lineTildeFloat(GrLineTilde* x, t_floatarg f) {
    float ms = (x->next_ms > 0.0f) ? x->next_ms : x->default_ms;
    x->next_ms = 0.0f;
    lineTildeStart(x, f, ms, *x->default_easing, 0.0f, 0.0f);
}

void lineTildeList(GrLineTilde* x, t_symbol*, int argc, t_atom* argv) {
    if (argc < 1 || argv[0].a_type != A_FLOAT) return;
    float target = atom_getfloat(&argv[0]);
    float ms = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(&argv[1])
             : ((x->next_ms > 0.0f) ? x->next_ms : x->default_ms);
    x->next_ms = 0.0f;
    std::string e = (argc >= 3) ? cleanEasing(atomToStr(argv[2])) : *x->default_easing;
    float p1 = (argc >= 4 && argv[3].a_type == A_FLOAT) ? atom_getfloat(&argv[3]) : 0.0f;
    float p2 = (argc >= 5 && argv[4].a_type == A_FLOAT) ? atom_getfloat(&argv[4]) : 0.0f;
    lineTildeStart(x, target, ms, e, p1, p2);
}

void lineTildeSet(GrLineTilde* x, t_floatarg f) {
    x->active = false;
    x->current = f;
    x->target_val = f;
    x->next_ms = 0.0f;
}

void lineTildeStop(GrLineTilde* x) {
    x->active = false;
    x->target_val = x->current;
}

void lineTildeAnything(GrLineTilde* x, t_symbol* s, int argc, t_atom* argv) {
    const std::string sel = s ? s->s_name : "";
    if (sel == "easing" || sel == "curve") {
        if (argc >= 1) *x->default_easing = cleanEasing(joinAtoms(argc, argv));
    } else if (sel == "ms" || sel == "linems") {
        if (argc >= 1 && argv[0].a_type == A_FLOAT) x->default_ms = std::max(0.0f, atom_getfloat(&argv[0]));
    } else if (sel == "set" && argc >= 1 && argv[0].a_type == A_FLOAT) {
        lineTildeSet(x, atom_getfloat(&argv[0]));
    } else if (sel == "stop") {
        lineTildeStop(x);
    } else {
        pd_error(x, "gr.line~: unknown message '%s'", sel.c_str());
    }
}

t_int* lineTildePerform(t_int* w) {
    auto* x = reinterpret_cast<GrLineTilde*>(w[1]);
    auto* out = reinterpret_cast<t_sample*>(w[2]);
    const int n = static_cast<int>(w[3]);

    if (!x->active) {
        const t_sample v = static_cast<t_sample>(x->current);
        for (int i = 0; i < n; ++i) out[i] = v;
        return w + 4;
    }

    for (int i = 0; i < n; ++i) {
        if (!x->active) {
            out[i] = static_cast<t_sample>(x->current);
            continue;
        }
        x->elapsed_samples += 1.0;
        const double t = std::clamp(x->elapsed_samples / x->total_samples, 0.0, 1.0);
        const float k = gramsci::Easing::evaluate(static_cast<float>(t), *x->active_easing, x->p1, x->p2);
        x->current = x->start_val + (x->target_val - x->start_val) * k;
        out[i] = static_cast<t_sample>(x->current);
        if (t >= 1.0) {
            x->active = false;
            x->current = x->target_val;
            if (x->done_clk) clock_delay(x->done_clk, 0.0);
        }
    }
    return w + 4;
}

void lineTildeDsp(GrLineTilde* x, t_signal** sp) {
    x->sr = (sp[0]->s_sr > 0.0) ? sp[0]->s_sr : 44100.0;
    dsp_add(lineTildePerform, 3, x, sp[0]->s_vec, sp[0]->s_n);
}

void registerClasses() {
    static bool done = false;
    if (done) return;
    done = true;

    line_class = class_new(gensym("gr.line"), reinterpret_cast<t_newmethod>(lineNew),
                           reinterpret_cast<t_method>(lineFree), sizeof(GrLine), CLASS_DEFAULT, A_GIMME, 0);
    class_addbang(line_class, reinterpret_cast<t_method>(lineBang));
    class_addfloat(line_class, reinterpret_cast<t_method>(lineFloat));
    class_addlist(line_class, reinterpret_cast<t_method>(lineList));
    class_addmethod(line_class, reinterpret_cast<t_method>(lineSet), gensym("set"), A_FLOAT, 0);
    class_addmethod(line_class, reinterpret_cast<t_method>(lineStop), gensym("stop"), A_NULL);
    class_addanything(line_class, reinterpret_cast<t_method>(lineAnything));

    line_tilde_class = class_new(gensym("gr.line~"), reinterpret_cast<t_newmethod>(lineTildeNew),
                                 reinterpret_cast<t_method>(lineTildeFree), sizeof(GrLineTilde), CLASS_DEFAULT, A_GIMME, 0);
    class_addfloat(line_tilde_class, reinterpret_cast<t_method>(lineTildeFloat));
    class_addlist(line_tilde_class, reinterpret_cast<t_method>(lineTildeList));
    class_addmethod(line_tilde_class, reinterpret_cast<t_method>(lineTildeSet), gensym("set"), A_FLOAT, 0);
    class_addmethod(line_tilde_class, reinterpret_cast<t_method>(lineTildeStop), gensym("stop"), A_NULL);
    class_addanything(line_tilde_class, reinterpret_cast<t_method>(lineTildeAnything));
    class_addmethod(line_tilde_class, reinterpret_cast<t_method>(lineTildeDsp), gensym("dsp"), A_CANT, 0);

    class_sethelpsymbol(line_class, gensym("gr.line"));
    class_sethelpsymbol(line_tilde_class, gensym("gr.line~"));
}

} // namespace

extern "C" void setup_gr0x2eline(void) { registerClasses(); }
extern "C" void setup_gr0x2eline_tilde(void) { registerClasses(); }
