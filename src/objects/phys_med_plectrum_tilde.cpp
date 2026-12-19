/**
 * @file phys_med_plectrum_tilde.cpp
 * @brief gr.phys.med.plectrum~ - bilateral plectrum mediator with snap-back
 *
 * Inlet 0: string position signal + messages (bang, float, stiffness, damping, breakingforce, clear)
 * Inlet 1: plectrum position signal (optional; 0 when unconnected)
 * Outlet 0: plucking force signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysMedPlectrum : public gramsci::phys::Box<GrPhysMedPlectrum> {
public:
    static constexpr const char* kName = "gr.phys.med.plectrum~";
    static constexpr const char* kSummarySample = "  K 00.0  Fb 0.00";

    gramsci::phys::BilateralPlectrum dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.stiffness = std::clamp(v, 0.0f, 200.0f);
                else if (k == 1) dsp.breakingForce = std::clamp(v, 0.01f, 10.0f);
                else if (k == 2) dsp.damping = std::clamp(v, 0.0001f, 1.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addSignalInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysMedPlectrum*>(w[1]);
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
        dsp_add(&GrPhysMedPlectrum::performCallback, 5, this, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[0]->s_n);
    }

    void onBang(int) { dsp.trigger(0.5f); }
    void onFloat(int, float f) { dsp.trigger(f); }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "stiffness" || key == "k") && num) dsp.stiffness = std::clamp(v, 0.0f, 200.0f);
        else if (key == "damping" && num) dsp.damping = std::clamp(v, 0.0001f, 1.0f);
        else if ((key == "breakingforce" || key == "fb") && num) dsp.breakingForce = std::clamp(v, 0.01f, 10.0f);
        else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Bilateral Plectrum");
        b.addFloat("Stiffness (K)", "stiffness", dsp.stiffness, 0.0f, 200.0f);
        b.addFloat("Breaking force", "breakingforce", dsp.breakingForce, 0.01f, 10.0f);
        b.addFloat("Damping", "damping", dsp.damping, 0.0001f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  K %.1f  Fb %.2f", static_cast<double>(dsp.stiffness), static_cast<double>(dsp.breakingForce));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2emed0x2eplectrum_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysMedPlectrum::registerClass("gr.phys.med.plectrum~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2emed0x2eplectrum0x7e(void) { setup_gr0x2ephys0x2emed0x2eplectrum_tilde(); }
