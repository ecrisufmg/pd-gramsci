/**
 * @file phys_acc_prep_tilde.cpp
 * @brief gr.phys.acc.prep~ - prepared-string / plate rattle and buzz accessory
 *
 * Inlet 0: audio signal + messages (amount, threshold, freq, q, clear)
 * Inlet 1: float amount (0..2)
 * Outlet 0: prepared signal with rattle/buzz
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysAccPrep : public gramsci::phys::Box<GrPhysAccPrep> {
public:
    static constexpr const char* kName = "gr.phys.acc.prep~";
    static constexpr const char* kSummarySample = "  amt 0.00  f 0000.0";

    gramsci::phys::PrepAccessory dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.amount = std::clamp(v, 0.0f, 2.0f);
                else if (k == 1) dsp.threshold = std::clamp(v, 0.001f, 0.9f);
                else if (k == 2) dsp.buzzFreq = std::clamp(v, 50.0f, 12000.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        dsp.updateCoeffs();
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysAccPrep*>(w[1]);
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
        dsp_add(&GrPhysAccPrep::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("amount", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "amount" || key == "amt") && num) dsp.amount = std::clamp(v, 0.0f, 2.0f);
        else if ((key == "threshold" || key == "thr") && num) dsp.threshold = std::clamp(v, 0.001f, 0.9f);
        else if ((key == "freq" || key == "buzz_freq") && num) {
            dsp.buzzFreq = std::clamp(v, 50.0f, 12000.0f);
            dsp.updateCoeffs();
        } else if (key == "note" && num) {
            const double hz = 440.0 * std::pow(2.0, (static_cast<double>(v) - 69.0) / 12.0);
            dsp.buzzFreq = std::clamp(static_cast<float>(hz), 50.0f, 12000.0f);
            dsp.updateCoeffs();
        } else if (key == "q" && num) {
            dsp.q = std::clamp(v, 0.5f, 40.0f);
            dsp.updateCoeffs();
        } else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Prepared Accessory");
        b.addFloat("Rattle / buzz amount", "amount", dsp.amount, 0.0f, 2.0f);
        b.addFloat("Threshold", "threshold", dsp.threshold, 0.001f, 0.9f);
        b.addFloat("Buzz frequency (Hz)", "freq", dsp.buzzFreq, 50.0f, 12000.0f);
        b.addFloat("Buzz Q", "q", dsp.q, 0.5f, 40.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  amt %.2f  f %.0f", static_cast<double>(dsp.amount), static_cast<double>(dsp.buzzFreq));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eacc0x2eprep_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysAccPrep::registerClass("gr.phys.acc.prep~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eacc0x2eprep0x7e(void) { setup_gr0x2ephys0x2eacc0x2eprep_tilde(); }
