/**
 * @file osc.cpp
 * @brief gr.oscil / gr.oscil~ - modulation oscillators without a graphical interface
 *
 * Shapes: sin cos tri saw isaw sqr phs rand srand glottis bow arch trap, chosen with @shape, as an argument or by message.
 * The waveforms are not band limited: they are meant for modulation.
 *
 * gr.oscil~ computes a signal. gr.oscil sends numbers on its own clock, every 10 ms unless another interval
 * is chosen (DSP not needed), or in block mode one per DSP cycle, as if sampled by [bang~].
 *
 * Arguments: [shape] [freq] [phase] [width]
 * Attributes: @shape @freq @period @phase @width @range lo hi @seed; gr.oscil also @interval @rate @block @run
 */

#include "m_pd.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace {

enum Shape { SIN, COS, TRI, SAW, ISAW, SQR, PHS, RAND, SRAND, GLOTTIS, BOW, ARCH, TRAP, kShapes };
const char* const kShapeNames[kShapes] = {
    "sin", "cos", "tri", "saw", "isaw", "sqr", "phs", "rand", "srand", "glottis", "bow", "arch", "trap"
};

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 6.283185307179586;
constexpr double kMinInterval = 0.1;     // ms
constexpr double kDefaultInterval = 10.0; // ms

int shapeFromName(const char* name) {
    for (int i = 0; i < kShapes; ++i)
        if (!std::strcmp(name, kShapeNames[i])) return i;
    return -1;
}

// ---------------------------------------------------------------- the oscillator itself
struct Wave {
    int shape;
    double phase;          // position in the cycle, 0..1
    long long cycle;       // cycles completed (random shapes change once per cycle)
    t_float offset;        // phase offset, in cycles
    t_float width;         // duty cycle of sqr, position of the peak of tri, open quotient / asymmetry
    t_float skew;          // peak/asymmetry within the active phase (0..1)
    t_float curve;         // corner / slope shaping (> 0)
    t_float lo, hi;
    bool user_range;       // false: the range follows the shape
    uint32_t random_state;
    long long random_cycle;
    float current, next;   // random values of this cycle and of the following one

    void init() {
        static uint32_t instances = 0;
        shape = SIN;
        phase = 0.0;
        cycle = 0;
        offset = 0;
        width = 0.5f;
        skew = 0.5f;
        curve = 1.0f;
        user_range = false;
        defaultRange();
        seed(0x9E3779B9u * ++instances);
    }

    void defaultRange() {
        if (user_range) return;
        const bool unipolar = (shape == PHS || shape == GLOTTIS || shape == ARCH || shape == TRAP);
        lo = unipolar ? 0.0f : -1.0f;
        hi = 1.0f;
    }

    void setShape(int s) {
        shape = s;
        defaultRange();
    }

    float random() {                       // xorshift, 0..1
        random_state ^= random_state << 13;
        random_state ^= random_state >> 17;
        random_state ^= random_state << 5;
        return static_cast<float>((random_state >> 8) / 16777216.0);
    }

    void seed(uint32_t s) {
        random_state = s ? s : 0x6D2B79F5u;
        for (int i = 0; i < 8; ++i) random();
        current = random();
        next = random();
        random_cycle = cycle;
    }

    void reset(double p) {
        phase = p - std::floor(p);
        cycle = 0;
        random_cycle = 0;
    }

    void advance(double cycles) {
        if (!std::isfinite(cycles)) return;
        phase += cycles;
        const double whole = std::floor(phase);
        if (whole != 0.0) {
            phase -= whole;
            cycle += static_cast<long long>(std::clamp(whole, -1e15, 1e15));
        }
    }

    // Value at the current position, shifted by the offset plus `extra` (in cycles)
    float value(float extra) {
        double q = phase + offset + extra;
        if (!std::isfinite(q)) q = phase;
        const double whole = std::floor(q);
        const double p = q - whole;
        const double w = std::clamp(static_cast<double>(width), 0.0, 1.0);
        double u = 0.0;                    // 0..1, then mapped to the range
        switch (shape) {
            case SIN: u = 0.5 + 0.5 * std::sin(kTwoPi * p); break;
            case COS: u = 0.5 + 0.5 * std::cos(kTwoPi * p); break;
            case TRI: u = p < w ? p / w : (w < 1.0 ? (1.0 - p) / (1.0 - w) : 1.0); break;
            case SAW: u = p; break;
            case ISAW: u = 1.0 - p; break;
            case SQR: u = p < w ? 1.0 : 0.0; break;
            case PHS: u = p; break;
            case GLOTTIS: {
                const double oq = std::clamp(w, 0.05, 0.99);
                if (p < oq) {
                    const double t = p / oq;
                    const double sk = std::clamp(static_cast<double>(skew), 0.05, 0.95);
                    const double cv = std::max(0.15, static_cast<double>(curve));
                    if (t < sk) {
                        const double s = t / sk;
                        u = 0.5 - 0.5 * std::cos(kPi * s);
                    } else {
                        const double s = (1.0 - t) / (1.0 - sk);
                        u = std::pow(std::sin(0.5 * kPi * s), cv);
                    }
                }
                break;
            }
            case BOW: {
                const double bw = std::clamp(w, 0.05, 0.95);
                const double edge = std::clamp(static_cast<double>(curve) * 0.22, 0.0, 0.49);
                const bool pos = p < bw;
                const double t = pos ? (p / bw) : ((p - bw) / (1.0 - bw));
                double b = 1.0;
                if (edge > 1e-4) {
                    if (t < edge) b = std::sin(0.5 * kPi * (t / edge));
                    else if (t > 1.0 - edge) b = std::sin(0.5 * kPi * ((1.0 - t) / edge));
                }
                if (!pos) b = -b;
                u = 0.5 + 0.5 * b;
                break;
            }
            case ARCH: {
                const double aw = std::clamp(w, 0.02, 1.0);
                if (p < aw) {
                    const double t = p / aw;
                    const double sk = std::clamp(static_cast<double>(skew), 0.02, 0.98);
                    const double cv = std::max(0.15, static_cast<double>(curve));
                    const double s = t < sk ? (t / sk) : ((1.0 - t) / (1.0 - sk));
                    u = std::pow(0.5 - 0.5 * std::cos(kPi * s), cv);
                }
                break;
            }
            case TRAP: {
                const double tw = std::clamp(w, 0.02, 1.0);
                if (p < tw) {
                    const double t = p / tw;
                    const double sk = std::clamp(static_cast<double>(skew), 0.02, 0.98);
                    const double ramp = std::clamp(static_cast<double>(curve) * 0.25, 0.0, 0.49);
                    const double rise = std::clamp(2.0 * ramp * sk, 0.0, 0.98);
                    const double fall = std::clamp(2.0 * ramp * (1.0 - sk), 0.0, 0.98 - rise);
                    if (rise > 1e-4 && t < rise) u = t / rise;
                    else if (fall > 1e-4 && t > 1.0 - fall) u = (1.0 - t) / fall;
                    else u = 1.0;
                }
                break;
            }
            default: {
                const long long now = cycle + static_cast<long long>(std::clamp(whole, -1e15, 1e15));
                if (now != random_cycle) {
                    current = now == random_cycle + 1 ? next : random();
                    next = random();
                    random_cycle = now;
                }
                u = shape == RAND ? current : current + (next - current) * (0.5 - 0.5 * std::cos(0.5 * kTwoPi * p));
            }
        }
        return static_cast<float>(lo + u * (static_cast<double>(hi) - lo));
    }
};

// How often gr.oscil sends a value
struct Timing {
    double interval;       // ms between values
    int block;             // 1: one value per DSP cycle instead
    int run;

    // interval <ms> or rate <Hz>; false when the number is not positive
    bool set(bool is_rate, double v) {
        if (!(v > 0)) return false;
        interval = std::max(is_rate ? 1000.0 / v : v, kMinInterval);
        block = 0;
        return true;
    }
};

// Creation arguments; the timing is only given by gr.oscil
void parseArguments(void* owner, Wave& w, t_float& freq, Timing* timing, int argc, t_atom* argv) {
    int position = 0, i = 0;
    for (; i < argc; ++i) {
        if (argv[i].a_type == A_FLOAT) {
            const t_float v = atom_getfloat(&argv[i]);
            if (position == 0) freq = v;
            else if (position == 1) w.offset = v;
            else if (position == 2) w.width = v;
            ++position;
            continue;
        }
        const char* word = atom_getsymbol(&argv[i])->s_name;
        if (word[0] == '@') break;
        const int s = shapeFromName(word);
        if (s >= 0) w.setShape(s);
        else pd_error(owner, "gr.oscil: unknown argument \"%s\"", word);
    }
    while (i < argc) {
        const std::string key = atom_getsymbol(&argv[i])->s_name;
        const int first = ++i;
        while (i < argc && !(argv[i].a_type == A_SYMBOL && atom_getsymbol(&argv[i])->s_name[0] == '@')) ++i;
        const int n = i - first;
        const t_float a = n > 0 ? atom_getfloat(&argv[first]) : 0;
        if (key == "@shape" && n > 0) {
            const int s = shapeFromName(atom_getsymbol(&argv[first])->s_name);
            if (s >= 0) w.setShape(s);
            else pd_error(owner, "gr.oscil: unknown shape");
        } else if (key == "@freq" && n > 0) freq = a;
        else if (key == "@period" && n > 0 && a != 0) freq = 1000.0f / a;
        else if (key == "@phase" && n > 0) w.offset = a;
        else if (key == "@width" && n > 0) w.width = a;
        else if (key == "@skew" && n > 0) w.skew = a;
        else if (key == "@curve" && n > 0) w.curve = a;
        else if (key == "@range" && n > 1) {
            w.lo = a;
            w.hi = atom_getfloat(&argv[first + 1]);
            w.user_range = true;
        } else if (key == "@seed" && n > 0) w.seed(static_cast<uint32_t>(a));
        else if (key == "@presetname") continue;       // see presetName()
        else if (timing && (key == "@interval" || key == "@rate") && n > 0 && timing->set(key == "@rate", a)) continue;
        else if (timing && key == "@block") timing->block = n == 0 || a != 0;
        else if (timing && key == "@run") timing->run = n == 0 || a != 0;
        else pd_error(owner, "gr.oscil: unknown or incomplete attribute %s", key.c_str());
    }
}

// Messages shared by the two objects; false when the selector is not one of them
bool commonMessage(Wave& w, t_float& freq, t_symbol* s, int argc, t_atom* argv) {
    const std::string m = s->s_name;
    const t_float a = argc > 0 ? atom_getfloat(argv) : 0;
    int shape = shapeFromName(s->s_name);
    if (shape >= 0) w.setShape(shape);
    else if (m == "shape" && argc > 0 && (shape = shapeFromName(atom_getsymbol(argv)->s_name)) >= 0) w.setShape(shape);
    else if (m == "freq" && argc > 0) freq = a;
    else if (m == "period" && argc > 0 && a != 0) freq = 1000.0f / a;
    else if (m == "phase" && argc > 0) w.offset = a;
    else if (m == "width" && argc > 0) w.width = a;
    else if (m == "skew" && argc > 0) w.skew = a;
    else if (m == "curve" && argc > 0) w.curve = a;
    else if (m == "range" && argc > 1) {
        w.lo = a;
        w.hi = atom_getfloat(argv + 1);
        w.user_range = true;
    } else if (m == "range") {             // without numbers: the range of the shape
        w.user_range = false;
        w.defaultRange();
    } else if (m == "reset") w.reset(a);
    else if (m == "seed" && argc > 0) w.seed(static_cast<uint32_t>(a));
    else return false;
    return true;
}

// ---------------------------------------------------------------- presets
// The messages [gr.preset] exchanges with an object (see gramsci.hpp). A preset finds these objects by
// @presetname or else by their position among the objects of the same class. `run` is null for gr.oscil~.
void presetKey(t_symbol* name, t_symbol* receiver) {
    if (!name || !receiver->s_thing) return;
    t_atom a[2];
    SETSYMBOL(&a[0], name);
    SETFLOAT(&a[1], 0);                    // chosen by the user
    pd_typedmess(receiver->s_thing, gensym("key"), 2, a);
}

// the words after @presetname in the object's box
t_symbol* presetName(int argc, const t_atom* argv) {
    std::string name;
    bool inside = false;
    for (int i = 0; i < argc; ++i) {
        char word[MAXPDSTRING];
        atom_string(const_cast<t_atom*>(argv + i), word, sizeof word);
        if (argv[i].a_type == A_SYMBOL && atom_getsymbol(const_cast<t_atom*>(argv + i))->s_name[0] == '@')
            inside = !std::strcmp(word, "@presetname");
        else if (inside)
            name += (name.empty() ? "" : " ") +
                    std::string(argv[i].a_type == A_SYMBOL ? atom_getsymbol(const_cast<t_atom*>(argv + i))->s_name : word);
    }
    return name.empty() ? nullptr : gensym(name.c_str());
}

void presetState(const Wave& w, t_float freq, const int* run, t_symbol* receiver) {
    auto send = [&](const char* selector, int n, const t_float* values, const char* word = nullptr) {
        t_atom a[3];
        SETSYMBOL(&a[0], gensym(selector));
        if (word) SETSYMBOL(&a[1], gensym(word));
        for (int i = 0; i < n; ++i) SETFLOAT(&a[i + 1], values[i]);
        if (receiver->s_thing) pd_typedmess(receiver->s_thing, gensym("data"), 1 + (word ? 1 : n), a);
    };
    send("shape", 0, nullptr, kShapeNames[w.shape]);
    send("freq", 1, &freq);
    send("phase", 1, &w.offset);
    send("width", 1, &w.width);
    send("skew", 1, &w.skew);
    send("curve", 1, &w.curve);
    const t_float range[2] = {w.lo, w.hi};
    send("range", w.user_range ? 2 : 0, range);        // without numbers: the range of the shape
    if (run) {
        const t_float on = *run != 0 ? 1.0f : 0.0f;
        send("start", 1, &on);
    }
}

// ---------------------------------------------------------------- gr.oscil (numbers)
t_class* control_class = nullptr;

struct Control {
    t_object obj;
    Wave wave;
    t_float freq;
    Timing timing;
    double last;           // logical time up to which the phase is computed
    t_clock* clock;
    t_outlet* out;
    t_symbol* name;        // @presetname, or null
};

// Moves the phase up to the present
void controlUpdate(Control* x) {
    const double elapsed = clock_gettimesince(x->last);
    x->last = clock_getlogicaltime();
    if (x->timing.run) x->wave.advance(x->freq * elapsed * 0.001);
}

void controlOutput(Control* x) { outlet_float(x->out, x->wave.value(0.0f)); }

void controlSchedule(Control* x) {
    if (x->timing.run && !x->timing.block) clock_delay(x->clock, 0);
    else clock_unset(x->clock);
}

void controlTick(Control* x) {
    if (!x->timing.run) return;
    controlUpdate(x);
    if (!x->timing.block) clock_delay(x->clock, x->timing.interval);   // before the output, which may send [stop(
    controlOutput(x);
}

t_int* controlPerform(t_int* w) {
    Control* x = reinterpret_cast<Control*>(w[1]);
    if (x->timing.run && x->timing.block) clock_delay(x->clock, 0);   // as [bang~] does
    return w + 2;
}

void controlDsp(Control* x, t_signal**) { dsp_add(controlPerform, 1, x); }

void controlBang(Control* x) {
    controlUpdate(x);
    controlOutput(x);
}

void controlFloat(Control* x, t_floatarg f) {
    controlUpdate(x);
    x->freq = f;
}

void controlRun(Control* x, bool run) {
    controlUpdate(x);
    if (run == (x->timing.run != 0)) return;
    x->timing.run = run;
    controlSchedule(x);
}

void controlAnything(Control* x, t_symbol* s, int argc, t_atom* argv) {
    controlUpdate(x);                     // the old settings hold until now
    const std::string m = s->s_name;
    const t_float a = argc > 0 ? atom_getfloat(argv) : 0;
    if (m == "start") controlRun(x, argc == 0 || a != 0);
    else if (m == "stop") controlRun(x, false);
    else if ((m == "interval" || m == "rate") && argc > 0) {
        if (x->timing.set(m == "rate", a)) controlSchedule(x);
        else pd_error(x, "gr.oscil: %s needs a positive number (send [block( for one value per DSP cycle)", s->s_name);
    } else if (m == "block") {
        x->timing.block = argc == 0 || a != 0;
        controlSchedule(x);
    } else if (!commonMessage(x->wave, x->freq, s, argc, argv)) {
        pd_error(x, "gr.oscil: no method for \"%s\"", s->s_name);
    }
}

void controlPreset(Control* x, t_symbol*, int argc, t_atom* argv) {
    if (argc < 2 || argv[0].a_type != A_SYMBOL || argv[1].a_type != A_SYMBOL) return;
    const std::string what = atom_getsymbol(argv)->s_name;
    if (what == "get") presetState(x->wave, x->freq, &x->timing.run, atom_getsymbol(argv + 1));
    else if (what == "key") presetKey(x->name, atom_getsymbol(argv + 1));
    else if (what == "set") controlAnything(x, atom_getsymbol(argv + 1), argc - 2, argv + 2);
}

void* controlNew(t_symbol*, int argc, t_atom* argv) {
    Control* x = reinterpret_cast<Control*>(pd_new(control_class));
    x->wave.init();
    x->freq = 1;
    x->timing = {kDefaultInterval, 0, 1};
    parseArguments(x, x->wave, x->freq, &x->timing, argc, argv);
    x->name = presetName(argc, argv);
    x->last = clock_getlogicaltime();
    x->clock = clock_new(x, reinterpret_cast<t_method>(controlTick));
    floatinlet_new(&x->obj, &x->wave.offset);
    floatinlet_new(&x->obj, &x->wave.width);
    x->out = outlet_new(&x->obj, &s_float);
    controlSchedule(x);
    return x;
}

void controlFree(Control* x) { clock_free(x->clock); }

// ---------------------------------------------------------------- gr.oscil~ (signal)
t_class* signal_class = nullptr;

struct Signal {
    t_object obj;
    t_float freq;          // used while no signal is connected to the left inlet
    Wave wave;
    double sr;
    t_symbol* name;        // @presetname, or null
};

t_int* signalPerform(t_int* w) {
    Signal* x = reinterpret_cast<Signal*>(w[1]);
    const t_sample* freq = reinterpret_cast<t_sample*>(w[2]);
    const t_sample* offset = reinterpret_cast<t_sample*>(w[3]);
    t_sample* out = reinterpret_cast<t_sample*>(w[4]);
    const int n = static_cast<int>(w[5]);
    const double step = 1.0 / x->sr;
    for (int i = 0; i < n; ++i) {
        const t_sample f = freq[i], o = offset[i];     // read first: the output may share a vector
        out[i] = x->wave.value(o);
        x->wave.advance(f * step);
    }
    return w + 6;
}

void signalDsp(Signal* x, t_signal** sp) {
    x->sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
    dsp_add(signalPerform, 5, x, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, static_cast<t_int>(sp[0]->s_n));
}

void signalAnything(Signal* x, t_symbol* s, int argc, t_atom* argv) {
    if (!commonMessage(x->wave, x->freq, s, argc, argv)) pd_error(x, "gr.oscil~: no method for \"%s\"", s->s_name);
}

void signalPreset(Signal* x, t_symbol*, int argc, t_atom* argv) {
    if (argc < 2 || argv[0].a_type != A_SYMBOL || argv[1].a_type != A_SYMBOL) return;
    const std::string what = atom_getsymbol(argv)->s_name;
    if (what == "get") presetState(x->wave, x->freq, nullptr, atom_getsymbol(argv + 1));
    else if (what == "key") presetKey(x->name, atom_getsymbol(argv + 1));
    else if (what == "set") signalAnything(x, atom_getsymbol(argv + 1), argc - 2, argv + 2);
}

void* signalNew(t_symbol*, int argc, t_atom* argv) {
    Signal* x = reinterpret_cast<Signal*>(pd_new(signal_class));
    x->wave.init();
    x->freq = 1;
    x->sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
    parseArguments(x, x->wave, x->freq, nullptr, argc, argv);
    x->name = presetName(argc, argv);
    signalinlet_new(&x->obj, 0);              // phase modulation, added to the phase offset
    floatinlet_new(&x->obj, &x->wave.width);
    outlet_new(&x->obj, &s_signal);
    return x;
}

// ---------------------------------------------------------------- classes
// Pd calls a constructor registered with A_GIMME with these arguments
t_newmethod constructor(void* (*f)(t_symbol*, int, t_atom*)) {
    return reinterpret_cast<t_newmethod>(reinterpret_cast<void*>(f));
}

void registerClasses() {
    static bool done = false;
    if (done) return;
    done = true;

    control_class = class_new(gensym("gr.oscil"), constructor(controlNew),
                              reinterpret_cast<t_method>(controlFree), sizeof(Control), CLASS_DEFAULT, A_GIMME, 0);
    class_addbang(control_class, reinterpret_cast<t_method>(controlBang));
    class_addfloat(control_class, reinterpret_cast<t_method>(controlFloat));
    class_addanything(control_class, reinterpret_cast<t_method>(controlAnything));
    class_addmethod(control_class, reinterpret_cast<t_method>(controlDsp), gensym("dsp"), A_CANT, 0);
    class_addmethod(control_class, reinterpret_cast<t_method>(controlPreset), gensym("gr-preset"), A_GIMME, 0);

    signal_class = class_new(gensym("gr.oscil~"), constructor(signalNew), nullptr, sizeof(Signal),
                             CLASS_DEFAULT, A_GIMME, 0);
    CLASS_MAINSIGNALIN(signal_class, Signal, freq);
    class_addmethod(signal_class, reinterpret_cast<t_method>(signalDsp), gensym("dsp"), A_CANT, 0);
    class_addanything(signal_class, reinterpret_cast<t_method>(signalAnything));
    class_addmethod(signal_class, reinterpret_cast<t_method>(signalPreset), gensym("gr-preset"), A_GIMME, 0);

    class_sethelpsymbol(control_class, gensym("gr.oscil"));
    class_sethelpsymbol(signal_class, gensym("gr.oscil~"));
}

}  // namespace

// The library is installed under both names (see the Makefile); either one registers the two classes
extern "C" void setup_gr0x2eoscil(void) { registerClasses(); }
extern "C" void setup_gr0x2eoscil_tilde(void) { registerClasses(); }
