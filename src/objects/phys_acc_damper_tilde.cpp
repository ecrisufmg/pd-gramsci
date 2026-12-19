/**
 * @file phys_acc_damper_tilde.cpp
 * @brief gr.phys.acc.damper~ - dynamic felt damper accessory for note-off and sustain pedal
 *
 * Inlet 0: audio signal + messages (state, time, cutoff, felt, clear)
 * Inlet 1: float damper state (0 open/lifted .. 1 pressed/damped)
 * Outlet 0: damped signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysAccDamper : public gramsci::phys::Box<GrPhysAccDamper> {
public:
    static constexpr const char* kName = "gr.phys.acc.damper~";
    static constexpr const char* kSummarySample = "  st 0.00  t 35 ms";

    gramsci::phys::DamperAccessory dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.state = std::clamp(v, 0.0f, 1.0f);
                else if (k == 1) dsp.timeMs = std::clamp(v, 2.0f, 1000.0f);
                else if (k == 2) dsp.cutoff = std::clamp(v, 80.0f, 18000.0f);
                else if (k == 3) dsp.felt = std::clamp(v, 0.0f, 1.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        dsp.updateCoeffs();
        dsp.reset();
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysAccDamper*>(w[1]);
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
        dsp_add(&GrPhysAccDamper::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("state", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "state" || key == "damp" || key == "amount") && num) {
            dsp.state = std::clamp(v, 0.0f, 1.0f);
        } else if ((key == "time" || key == "release") && num) {
            dsp.timeMs = std::clamp(v, 2.0f, 1000.0f);
            dsp.updateCoeffs();
        } else if (key == "cutoff" && num) {
            dsp.cutoff = std::clamp(v, 80.0f, 18000.0f);
            dsp.updateCoeffs();
        } else if ((key == "felt" || key == "buzz") && num) {
            dsp.felt = std::clamp(v, 0.0f, 1.0f);
        } else if (key == "clear") {
            dsp.reset();
        } else {
            return false;
        }
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Damper Accessory");
        b.addFloat("State (0 open, 1 damped)", "state", dsp.state, 0.0f, 1.0f);
        b.addFloat("Ramp time (ms)", "time", dsp.timeMs, 2.0f, 1000.0f);
        b.addFloat("Cutoff (Hz)", "cutoff", dsp.cutoff, 80.0f, 18000.0f);
        b.addFloat("Felt contact", "felt", dsp.felt, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  st %.2f  t %.0f ms", static_cast<double>(dsp.state), static_cast<double>(dsp.timeMs));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eacc0x2edamper_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysAccDamper::registerClass("gr.phys.acc.damper~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eacc0x2edamper0x7e(void) { setup_gr0x2ephys0x2eacc0x2edamper_tilde(); }
