/**
 * @file phys_ctl_tonehole_tilde.cpp
 * @brief gr.phys.ctl.tonehole~ - woodwind tonehole shunt admittance control
 *
 * Inlet 0: wave signal + messages (open, cutoff, strength, clear)
 * Inlet 1: float open (0..1)
 * Outlet 0: filtered wave signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysCtlTonehole : public gramsci::phys::Box<GrPhysCtlTonehole> {
public:
    static constexpr const char* kName = "gr.phys.ctl.tonehole~";
    static constexpr const char* kSummarySample = "  open 0.00  fc 00000";

    gramsci::phys::ToneholeControl dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.open = std::clamp(v, 0.0f, 1.0f);
                else if (k == 1) dsp.cutoff = std::clamp(v, 80.0f, 18000.0f);
                else if (k == 2) dsp.strength = std::clamp(v, 0.0f, 1.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        dsp.shuntLP.setLowpass(static_cast<double>(dsp.cutoff), sr);
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysCtlTonehole*>(w[1]);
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
        dsp_add(&GrPhysCtlTonehole::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("open", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if (key == "open" && num) dsp.open = std::clamp(v, 0.0f, 1.0f);
        else if (key == "cutoff" && num) {
            dsp.cutoff = std::clamp(v, 80.0f, 18000.0f);
            dsp.shuntLP.setLowpass(static_cast<double>(dsp.cutoff), sr);
        } else if (key == "strength" && num) dsp.strength = std::clamp(v, 0.0f, 1.0f);
        else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Tonehole Control");
        b.addFloat("Open (0 closed .. 1 open)", "open", dsp.open, 0.0f, 1.0f);
        b.addFloat("Cutoff (Hz)", "cutoff", dsp.cutoff, 80.0f, 18000.0f);
        b.addFloat("Shunt strength", "strength", dsp.strength, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  open %.2f  fc %.0f", static_cast<double>(dsp.open), static_cast<double>(dsp.cutoff));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2ectl0x2etonehole_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysCtlTonehole::registerClass("gr.phys.ctl.tonehole~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2ectl0x2etonehole0x7e(void) { setup_gr0x2ephys0x2ectl0x2etonehole_tilde(); }
