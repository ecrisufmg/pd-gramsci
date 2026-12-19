/**
 * @file phys_shp_env_tilde.cpp
 * @brief gr.phys.shp.env~ - physical AR / ADSR envelope shaper
 *
 * Inlet 0: input signal (or 1.0 if unpatched/constant) + messages (bang, float gate, attack, decay, sustain, release, clear)
 * Inlet 1: float gate (0 off, >0 on)
 * Outlet 0: enveloped signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysShpEnv : public gramsci::phys::Box<GrPhysShpEnv> {
public:
    static constexpr const char* kName = "gr.phys.shp.env~";
    static constexpr const char* kSummarySample = "  A 000  D 000  R 000";

    gramsci::phys::EnvShaper dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.attackMs = std::clamp(v, 0.5f, 5000.0f);
                else if (k == 1) dsp.decayMs = std::clamp(v, 0.5f, 5000.0f);
                else if (k == 2) dsp.sustain = std::clamp(v, 0.0f, 1.0f);
                else if (k == 3) dsp.releaseMs = std::clamp(v, 0.5f, 10000.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysShpEnv*>(w[1]);
        auto* in = reinterpret_cast<const t_sample*>(w[2]);
        auto* out = reinterpret_cast<t_sample*>(w[3]);
        const int n = static_cast<int>(w[4]);
        for (int i = 0; i < n; ++i) {
            out[i] = static_cast<t_sample>(x->dsp.process(static_cast<float>(in[i])));
        }
        return w + 5;
    }

    void dspSetup(t_signal** sp) {
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            dsp.prepare(sr);
        }
        dsp_add(&GrPhysShpEnv::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onBang(int) { dsp.trigger(); }
    void onFloat(int, float f) { dsp.gate(f > 0.0f); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) dsp.gate(atom_getfloat(argv) > 0.0f);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "attack" || key == "a") && num) dsp.attackMs = std::clamp(v, 0.5f, 5000.0f);
        else if ((key == "decay" || key == "d") && num) dsp.decayMs = std::clamp(v, 0.5f, 5000.0f);
        else if ((key == "sustain" || key == "s") && num) dsp.sustain = std::clamp(v, 0.0f, 1.0f);
        else if ((key == "release" || key == "r") && num) dsp.releaseMs = std::clamp(v, 0.5f, 10000.0f);
        else if (key == "gate" && num) dsp.gate(v > 0.0f);
        else if (key == "trigger") dsp.trigger();
        else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Envelope Shaper");
        b.addFloat("Attack (ms)", "attack", dsp.attackMs, 0.5f, 5000.0f);
        b.addFloat("Decay (ms)", "decay", dsp.decayMs, 0.5f, 5000.0f);
        b.addFloat("Sustain", "sustain", dsp.sustain, 0.0f, 1.0f);
        b.addFloat("Release (ms)", "release", dsp.releaseMs, 0.5f, 10000.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  A %.0f  D %.0f  R %.0f",
                      static_cast<double>(dsp.attackMs),
                      static_cast<double>(dsp.decayMs),
                      static_cast<double>(dsp.releaseMs));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eshp0x2eenv_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysShpEnv::registerClass("gr.phys.shp.env~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eshp0x2eenv0x7e(void) { setup_gr0x2ephys0x2eshp0x2eenv_tilde(); }
