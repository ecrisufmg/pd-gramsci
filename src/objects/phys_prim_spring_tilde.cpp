/**
 * @file phys_prim_spring_tilde.cpp
 * @brief gr.phys.prim.spring~ - linear / stiffening / softening spring primitive
 *
 * Inlet 0: displacement signal + messages (stiffness, nonlinearity, rest, clear)
 * Inlet 1: float stiffness
 * Outlet 0: restoring force signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysPrimSpring : public gramsci::phys::Box<GrPhysPrimSpring> {
public:
    static constexpr const char* kName = "gr.phys.prim.spring~";
    static constexpr const char* kSummarySample = "  k 000.0  nl 0.00";

    gramsci::phys::SpringPrimitive dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.stiffness = std::clamp(v, 0.0f, 1000.0f);
                else if (k == 1) dsp.nonlinearity = std::clamp(v, -10.0f, 10.0f);
                else if (k == 2) dsp.rest = std::clamp(v, -1.0f, 1.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysPrimSpring*>(w[1]);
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
        dsp_add(&GrPhysPrimSpring::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("stiffness", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "stiffness" || key == "k") && num) dsp.stiffness = std::clamp(v, 0.0f, 1000.0f);
        else if ((key == "nonlinearity" || key == "nl") && num) dsp.nonlinearity = std::clamp(v, -10.0f, 10.0f);
        else if (key == "rest" && num) dsp.rest = std::clamp(v, -1.0f, 1.0f);
        else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Spring Primitive");
        b.addFloat("Stiffness (K)", "stiffness", dsp.stiffness, 0.0f, 1000.0f);
        b.addFloat("Nonlinearity (<0 soft, >0 stiff)", "nonlinearity", dsp.nonlinearity, -10.0f, 10.0f);
        b.addFloat("Rest offset", "rest", dsp.rest, -1.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  k %.1f  nl %.2f", static_cast<double>(dsp.stiffness), static_cast<double>(dsp.nonlinearity));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eprim0x2espring_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysPrimSpring::registerClass("gr.phys.prim.spring~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eprim0x2espring0x7e(void) { setup_gr0x2ephys0x2eprim0x2espring_tilde(); }
