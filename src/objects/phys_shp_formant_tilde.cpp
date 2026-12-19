/**
 * @file phys_shp_formant_tilde.cpp
 * @brief gr.phys.shp.formant~ - vowel / formant filter bank shaper
 *
 * Inlet 0: input signal + messages (vowel, shift, q, mix, clear)
 * Inlet 1: float vowel (0=a .. 4=u)
 * Outlet 0: formant-shaped signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysShpFormant : public gramsci::phys::Box<GrPhysShpFormant> {
public:
    static constexpr const char* kName = "gr.phys.shp.formant~";
    static constexpr const char* kSummarySample = "  vow 0.00  sh 0.00";

    gramsci::phys::FormantShaper dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.vowel = std::clamp(v, 0.0f, 4.0f);
                else if (k == 1) dsp.shift = std::clamp(v, 0.25f, 4.0f);
                else if (k == 2) dsp.mix = std::clamp(v, 0.0f, 1.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        dsp.updateCoeffs();
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysShpFormant*>(w[1]);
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
        dsp_add(&GrPhysShpFormant::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("vowel", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if (key == "vowel" && num) {
            dsp.vowel = std::clamp(v, 0.0f, 4.0f);
            dsp.updateCoeffs();
        } else if (key == "shift" && num) {
            dsp.shift = std::clamp(v, 0.25f, 4.0f);
            dsp.updateCoeffs();
        } else if (key == "q" && num) {
            dsp.qScale = std::clamp(v, 0.2f, 4.0f);
            dsp.updateCoeffs();
        } else if (key == "mix" && num) {
            dsp.mix = std::clamp(v, 0.0f, 1.0f);
        } else if (key == "clear") {
            dsp.reset();
        } else {
            return false;
        }
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Formant Shaper");
        b.addFloat("Vowel (0=a .. 4=u)", "vowel", dsp.vowel, 0.0f, 4.0f);
        b.addFloat("Frequency shift", "shift", dsp.shift, 0.25f, 4.0f);
        b.addFloat("Q scale", "q", dsp.qScale, 0.2f, 4.0f);
        b.addFloat("Mix", "mix", dsp.mix, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  vow %.2f  sh %.2f", static_cast<double>(dsp.vowel), static_cast<double>(dsp.shift));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eshp0x2eformant_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysShpFormant::registerClass("gr.phys.shp.formant~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eshp0x2eformant0x7e(void) { setup_gr0x2ephys0x2eshp0x2eformant_tilde(); }
