/**
 * @file phys_exc_noise_tilde.cpp
 * @brief gr.phys.exc.noise~ - filtered breath / turbulence noise exciter
 *
 * Inlet 0: level modulation signal + messages (cutoff, q, level, color, clear)
 * Inlet 1: float cutoff (Hz)
 * Outlet 0: filtered noise excitation signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysExcNoise : public gramsci::phys::Box<GrPhysExcNoise> {
public:
    static constexpr const char* kName = "gr.phys.exc.noise~";
    static constexpr const char* kSummarySample = "  fc 00000  q 00.0";

    gramsci::phys::NoiseExciter dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.cutoff = std::clamp(v, 20.0f, 18000.0f);
                else if (k == 1) dsp.q = std::clamp(v, 0.25f, 25.0f);
                else if (k == 2) dsp.level = std::clamp(v, 0.0f, 4.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        dsp.updateCoeffs();
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysExcNoise*>(w[1]);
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
        dsp_add(&GrPhysExcNoise::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("cutoff", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if (key == "cutoff" && num) {
            dsp.cutoff = std::clamp(v, 20.0f, 18000.0f);
            dsp.updateCoeffs();
        } else if (key == "q" && num) {
            dsp.q = std::clamp(v, 0.25f, 25.0f);
            dsp.updateCoeffs();
        } else if (key == "level" && num) {
            dsp.level = std::clamp(v, 0.0f, 4.0f);
        } else if (key == "color" && num) {
            dsp.color = std::clamp(v, 0.0f, 1.0f);
        } else if (key == "clear") {
            dsp.reset();
        } else {
            return false;
        }
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Noise Exciter");
        b.addFloat("Cutoff (Hz)", "cutoff", dsp.cutoff, 20.0f, 18000.0f);
        b.addFloat("Resonance (Q)", "q", dsp.q, 0.25f, 25.0f);
        b.addFloat("Level", "level", dsp.level, 0.0f, 4.0f);
        b.addFloat("Color (0 white .. 1 pink)", "color", dsp.color, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  fc %.0f  q %.1f", static_cast<double>(dsp.cutoff), static_cast<double>(dsp.q));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eexc0x2enoise_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysExcNoise::registerClass("gr.phys.exc.noise~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eexc0x2enoise0x7e(void) { setup_gr0x2ephys0x2eexc0x2enoise_tilde(); }
