/**
 * @file phys_prim_mass_tilde.cpp
 * @brief gr.phys.prim.mass~ - discrete mass primitive (force -> displacement/velocity)
 *
 * Inlet 0: force signal + messages (mass, damping, output, clear)
 * Inlet 1: float mass
 * Outlet 0: displacement (or velocity) signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysPrimMass : public gramsci::phys::Box<GrPhysPrimMass> {
public:
    static constexpr const char* kName = "gr.phys.prim.mass~";
    static constexpr const char* kSummarySample = "  m 0.000  damp 0.00";

    gramsci::phys::MassPrimitive dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.mass = std::clamp(v, 1e-4f, 10.0f);
                else if (k == 1) dsp.damping = std::clamp(v, 0.0f, 100.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysPrimMass*>(w[1]);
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
        dsp_add(&GrPhysPrimMass::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("mass", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "mass" || key == "m") && num) dsp.mass = std::clamp(v, 1e-4f, 10.0f);
        else if (key == "damping" && num) dsp.damping = std::clamp(v, 0.0f, 100.0f);
        else if (key == "output" && argc >= 1) {
            if (num) dsp.outputVel = (v >= 0.5f);
            else dsp.outputVel = (std::string(atom_getsymbol(argv)->s_name) == "vel");
        } else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Mass Primitive");
        b.addFloat("Mass", "mass", dsp.mass, 1e-4f, 10.0f);
        b.addFloat("Damping", "damping", dsp.damping, 0.0f, 100.0f);
        b.addCombo("Output", "output", dsp.outputVel ? 1 : 0, {"pos", "vel"});
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  m %.3f  damp %.2f", static_cast<double>(dsp.mass), static_cast<double>(dsp.damping));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eprim0x2emass_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysPrimMass::registerClass("gr.phys.prim.mass~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eprim0x2emass0x7e(void) { setup_gr0x2ephys0x2eprim0x2emass_tilde(); }
