/**
 * @file phys_med_hammer_tilde.cpp
 * @brief gr.phys.med.hammer~ - nonlinear hysteretic felt hammer mediator
 *
 * Inlet 0: hammer position signal + messages (stiffness, exponent, hysteresis, offset, clear)
 * Inlet 1: target position signal (optional; 0 when unconnected)
 * Outlet 0: contact force F(delta, delta_dot)
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysMedHammer : public gramsci::phys::Box<GrPhysMedHammer> {
public:
    static constexpr const char* kName = "gr.phys.med.hammer~";
    static constexpr const char* kSummarySample = "  K 000.0  p 0.00";

    gramsci::phys::HystereticHammer dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.stiffness = std::clamp(v, 0.0f, 1000.0f);
                else if (k == 1) dsp.exponent = std::clamp(v, 0.5f, 8.0f);
                else if (k == 2) dsp.hysteresis = std::clamp(v, 0.0f, 4.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addSignalInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysMedHammer*>(w[1]);
        auto* in0 = reinterpret_cast<const t_sample*>(w[2]);
        auto* in1 = reinterpret_cast<const t_sample*>(w[3]);
        auto* out = reinterpret_cast<t_sample*>(w[4]);
        const int n = static_cast<int>(w[5]);
        for (int i = 0; i < n; ++i) {
            out[i] = static_cast<t_sample>(x->dsp.process(static_cast<float>(in0[i]), static_cast<float>(in1[i])));
        }
        return w + 6;
    }

    void dspSetup(t_signal** sp) {
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            dsp.prepare(sr);
        }
        dsp_add(&GrPhysMedHammer::performCallback, 5, this, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[0]->s_n);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "stiffness" || key == "k") && num) dsp.stiffness = std::clamp(v, 0.0f, 1000.0f);
        else if ((key == "exponent" || key == "p") && num) dsp.exponent = std::clamp(v, 0.5f, 8.0f);
        else if ((key == "hysteresis" || key == "alpha") && num) dsp.hysteresis = std::clamp(v, 0.0f, 4.0f);
        else if (key == "offset" && num) dsp.offset = std::clamp(v, -1.0f, 1.0f);
        else if (key == "jitter" && num) dsp.jitter = std::clamp(v, 0.0f, 1.0f);
        else if ((key == "feedback" || key == "fb") && num) dsp.feedback = std::clamp(v, 0.0f, 2.0f);
        else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Hysteretic Hammer");
        b.addFloat("Stiffness (K)", "stiffness", dsp.stiffness, 0.0f, 1000.0f);
        b.addFloat("Exponent (p)", "exponent", dsp.exponent, 0.5f, 8.0f);
        b.addFloat("Hysteresis (alpha)", "hysteresis", dsp.hysteresis, 0.0f, 4.0f);
        b.addFloat("Offset", "offset", dsp.offset, -1.0f, 1.0f);
        b.addFloat("Strike jitter", "jitter", dsp.jitter, 0.0f, 1.0f);
        b.addFloat("Bidirectional feedback", "feedback", dsp.feedback, 0.0f, 2.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  K %.1f  p %.2f", static_cast<double>(dsp.stiffness), static_cast<double>(dsp.exponent));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2emed0x2ehammer_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysMedHammer::registerClass("gr.phys.med.hammer~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2emed0x2ehammer0x7e(void) { setup_gr0x2ephys0x2emed0x2ehammer_tilde(); }
