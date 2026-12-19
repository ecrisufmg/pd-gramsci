/**
 * @file phys_pluck_tilde.cpp
 * @brief gr.phys.pluck~ - plucked/plectrum excitation generator (no GUI)
 *
 * Inlet 0: audio passthrough + messages (bang, float velocity, pluck <amp> [width_ms] [bright],
 *          width <ms>, bright <0..1>, amp <v>, clear)
 * Inlet 1: float brightness (0..1)
 * Outlet 0: excitation force signal
 */

#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <new>
#include <string>

namespace {

constexpr int kMaxVoices = 8;
constexpr const char* kObj = "gr.phys.exc.pluck~";

struct PhysPluck {
    t_object* owner = nullptr;
    t_float width_ms;
    t_float bright;
    t_float amp;
    double sr;
    int next_voice;
    std::array<gramsci::phys::PluckVoice, kMaxVoices> voices;
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

void triggerVoice(PhysPluck* x, float vel, float widthMs, float bright) {
    const float v = std::max(0.0f, vel);
    if (v <= 0.0f) return;

    int idx = -1;
    for (int i = 0; i < kMaxVoices; ++i) {
        if (!x->voices[i].active) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        idx = x->next_voice;
        x->next_voice = (x->next_voice + 1) % kMaxVoices;
    }
    x->voices[idx].trigger(v, widthMs, bright, x->sr);
}

void pluck_bang(PhysPluck* x) {
    triggerVoice(x, static_cast<float>(x->amp), static_cast<float>(x->width_ms), static_cast<float>(x->bright));
}

void pluck_float(PhysPluck* x, t_floatarg f) {
    if (f > 0.0f) {
        triggerVoice(x, static_cast<float>(f) * static_cast<float>(x->amp),
                     static_cast<float>(x->width_ms), static_cast<float>(x->bright));
    }
}

bool applyMessage(PhysPluck* x, const std::string& key, int argc, t_atom* argv) {
    if (key == "pluck") {
        const float v = (argc >= 1 && argv[0].a_type == A_FLOAT)
                            ? atom_getfloat(argv) * static_cast<float>(x->amp)
                            : static_cast<float>(x->amp);
        const float w = (argc >= 2 && argv[1].a_type == A_FLOAT)
                            ? atom_getfloat(argv + 1)
                            : static_cast<float>(x->width_ms);
        const float b = (argc >= 3 && argv[2].a_type == A_FLOAT)
                            ? atom_getfloat(argv + 2)
                            : static_cast<float>(x->bright);
        triggerVoice(x, v, w, b);
    } else if (key == "width" && argc >= 1) {
        x->width_ms = std::clamp(atom_getfloat(argv), 0.4f, 30.0f);
    } else if ((key == "bright" || key == "tone") && argc >= 1) {
        x->bright = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "amp" && argc >= 1) {
        x->amp = std::max(0.0f, atom_getfloat(argv));
    } else if (key == "clear") {
        for (auto& v : x->voices) v.active = false;
    } else {
        return false;
    }
    return true;
}

t_int* pluck_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysPluck*>(w[1]);
    auto* in = reinterpret_cast<t_sample*>(w[2]);
    auto* out = reinterpret_cast<t_sample*>(w[3]);
    const int n = static_cast<int>(w[4]);

    for (int i = 0; i < n; ++i) {
        float sum = static_cast<float>(in[i]);
        for (auto& v : x->voices) {
            if (v.active) sum += v.nextSample();
        }
        out[i] = static_cast<t_sample>(sum);
    }
    return w + 5;
}

void pluck_dsp(PhysPluck* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        for (auto& v : x->voices) {
            if (v.active) v.init(sr, v.rng.state);
        }
    }
    dsp_add(pluck_perform, 4, x, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysPluck : public gramsci::phys::Box<GrPhysPluck> {
public:
    static constexpr const char* kName = "gr.phys.exc.pluck~";
    static constexpr const char* kSummarySample = "  width 00.0 ms  bright 0.00";

    PhysPluck s;

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.width_ms = 4.0f;
        s.bright = 0.6f;
        s.amp = 1.0f;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.next_voice = 0;
        for (int i = 0; i < kMaxVoices; ++i) {
            s.voices[i].init(s.sr, 0x2468ACE1u + static_cast<uint32_t>(i * 733));
            s.voices[i].active = false;
        }
        parseCreation(
            [&](int k, const t_atom& a) {
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) s.width_ms = std::clamp(v, 0.4f, 30.0f);
                else if (k == 1) s.bright = std::clamp(v, 0.0f, 1.0f);
                else if (k == 2) s.amp = std::max(0.0f, v);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { pluck_dsp(&s, sp); }
    void onBang(int) { pluck_bang(&s); }
    void onFloat(int, float f) { pluck_float(&s, f); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("bright", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool ok = applyMessage(&s, key, argc, argv);
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Pluck");
        b.addFloat("Pluck width (ms)", "width", s.width_ms, 0.4f, 30.0f);
        b.addFloat("Brightness", "bright", s.bright, 0.0f, 1.0f);
        b.addFloat("Amplitude", "amp", s.amp, 0.0f, 4.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  width %.1f ms  bright %.2f", static_cast<double>(s.width_ms), static_cast<double>(s.bright)); }
};

namespace {
void registerPluck() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysPluck::registerClass("gr.phys.exc.pluck~", true, CLASS_DEFAULT);
    GrPhysPluck::registerAlias("gr.phys.pluck~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2eexc0x2epluck_tilde(void) { registerPluck(); }
extern "C" void setup_gr0x2ephys0x2eexc0x2epluck0x7e(void) { registerPluck(); }
extern "C" void setup_gr0x2ephys0x2epluck_tilde(void) { registerPluck(); }
extern "C" void setup_gr0x2ephys0x2epluck0x7e(void) { registerPluck(); }
