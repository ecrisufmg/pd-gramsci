/**
 * @file phys_med_contact_tilde.cpp
 * @brief gr.phys.med.contact~ - unilateral fingerboard / barrier contact mediator
 *
 * Inlet 0: displacement signal + messages (stiffness, damping, offset, clear)
 * Inlet 1: float offset (barrier clearance)
 * Outlet 0: unilateral restoring force
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysMedContact : public gramsci::phys::Box<GrPhysMedContact> {
public:
    static constexpr const char* kName = "gr.phys.med.contact~";
    static constexpr const char* kSummarySample = "  K 000.0  off 0.00";

    gramsci::phys::UnilateralContact dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.stiffness = std::clamp(v, 0.0f, 1000.0f);
                else if (k == 1) dsp.damping = std::clamp(v, 0.0f, 10.0f);
                else if (k == 2) dsp.offset = std::clamp(v, -1.0f, 1.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysMedContact*>(w[1]);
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
        dsp_add(&GrPhysMedContact::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("offset", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "stiffness" || key == "k") && num) dsp.stiffness = std::clamp(v, 0.0f, 1000.0f);
        else if (key == "damping" && num) dsp.damping = std::clamp(v, 0.0f, 10.0f);
        else if (key == "offset" && num) dsp.offset = std::clamp(v, -1.0f, 1.0f);
        else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Unilateral Contact");
        b.addFloat("Stiffness (K)", "stiffness", dsp.stiffness, 0.0f, 1000.0f);
        b.addFloat("Damping", "damping", dsp.damping, 0.0f, 10.0f);
        b.addFloat("Offset", "offset", dsp.offset, -1.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  K %.1f  off %.2f", static_cast<double>(dsp.stiffness), static_cast<double>(dsp.offset));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2emed0x2econtact_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysMedContact::registerClass("gr.phys.med.contact~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2emed0x2econtact0x7e(void) { setup_gr0x2ephys0x2emed0x2econtact_tilde(); }
