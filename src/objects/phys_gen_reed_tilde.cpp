/**
 * @file phys_gen_reed_tilde.cpp
 * @brief gr.phys.gen.reed~ - single/double reed generator outputting 10ch gr_phys_link
 *
 * Inlet 0: pressure modulation signal + messages (mode single|double, pressure, emb, stiff, gain, noise, cutoff, stop, clear)
 * Inlet 1: float pressure (0..1.5)
 * Outlet 0: 10ch physical link (gr_phys_link.h)
 */

#include "gr_phys_box.h"
#include "gr_phys_link.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace {

namespace link = gramsci::phys::link;

class GrPhysGenReed : public gramsci::phys::Box<GrPhysGenReed> {
public:
    static constexpr const char* kName = "gr.phys.gen.reed~";
    static constexpr const char* kSummarySample = "  double  p 0.00";

    bool isDouble = false;
    double pressure = 0.0;
    double emb = 1.0;
    double stiff = 0.5;
    double gain = 1.0;
    double noise = 0.2;
    double cutoff = 3500.0;

    double sr = 44100.0;
    double smoothP = 0.0;
    double smoothCoeff = 0.01;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        updateSmooth();
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type == A_SYMBOL) {
                    const std::string s = atom_getsymbol(const_cast<t_atom*>(&a))->s_name;
                    if (s == "double" || s == "doublereed") isDouble = true;
                    else if (s == "single" || s == "singlereed") isDouble = false;
                } else if (a.a_type == A_FLOAT) {
                    const double v = static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a)));
                    if (k == 0) pressure = gramsci::phys::clampd(v, 0.0, 1.5);
                    else if (k == 1) emb = gramsci::phys::clampd(v, 0.2, 2.5);
                    else if (k == 2) stiff = gramsci::phys::clampd(v, 0.0, 1.0);
                }
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    void updateSmooth() noexcept {
        smoothCoeff = 1.0 - std::exp(-1.0 / (0.015 * std::max(1.0, sr)));
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysGenReed*>(w[1]);
        auto* in = reinterpret_cast<const t_sample*>(w[2]);
        auto* out = reinterpret_cast<t_sample*>(w[3]);
        const int n = static_cast<int>(w[4]);
        const double kind = static_cast<double>(x->isDouble ? link::SourceKind::DoubleReed : link::SourceKind::SingleReed);
        for (int i = 0; i < n; ++i) {
            const double targetP = gramsci::phys::clampd(x->pressure + static_cast<double>(in[i]), 0.0, 1.5);
            x->smoothP += x->smoothCoeff * (targetP - x->smoothP);
            link::write(out, n, link::kTagChannel, i, link::kTag / link::kScale);
            link::write(out, n, link::kTypeA, i, kind);
            link::write(out, n, link::kTypeB, i, kind);
            link::write(out, n, link::kXfade, i, 0.0);
            link::write(out, n, link::kDrive, i, x->smoothP);
            link::write(out, n, link::kParam1, i, x->emb);
            link::write(out, n, link::kParam2, i, x->stiff);
            link::write(out, n, link::kParam3, i, x->gain);
            link::write(out, n, link::kParam4, i, x->noise);
            link::write(out, n, link::kParam5, i, x->cutoff);
        }
        return w + 5;
    }

    void dspSetup(t_signal** sp) {
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            updateSmooth();
        }
        signal_setmultiout(&sp[1], link::kChannels);
        dsp_add(&GrPhysGenReed::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("pressure", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const double v = num ? static_cast<double>(atom_getfloat(argv)) : 0.0;
        using gramsci::phys::clampd;
        if (key == "mode" && argc >= 1) {
            if (num) isDouble = (v >= 0.5);
            else {
                const std::string m = atom_getsymbol(argv)->s_name;
                isDouble = (m == "double" || m == "doublereed");
            }
        } else if (key == "pressure" && num) pressure = clampd(v, 0.0, 1.5);
        else if (key == "emb" && num) emb = clampd(v, 0.2, 2.5);
        else if (key == "stiff" && num) stiff = clampd(v, 0.0, 1.0);
        else if (key == "gain" && num) gain = clampd(v, 0.0, 4.0);
        else if (key == "noise" && num) noise = clampd(v, 0.0, 3.0);
        else if (key == "cutoff" && num) cutoff = clampd(v, 100.0, 18000.0);
        else if (key == "stop") pressure = 0.0;
        else if (key == "clear") { pressure = 0.0; smoothP = 0.0; }
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Reed Generator");
        b.addCombo("Mode", "mode", isDouble ? 1 : 0, {"single", "double"});
        b.addFloat("Pressure", "pressure", static_cast<float>(pressure), 0.0f, 1.5f);
        b.addFloat("Embouchure", "emb", static_cast<float>(emb), 0.2f, 2.5f);
        b.addFloat("Stiffness", "stiff", static_cast<float>(stiff), 0.0f, 1.0f);
        b.addFloat("Gain", "gain", static_cast<float>(gain), 0.0f, 4.0f);
        b.addFloat("Noise", "noise", static_cast<float>(noise), 0.0f, 3.0f);
        b.addFloat("Cutoff (Hz)", "cutoff", static_cast<float>(cutoff), 100.0f, 18000.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %s  p %.2f", isDouble ? "double" : "single", pressure);
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2egen0x2ereed_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysGenReed::registerClass("gr.phys.gen.reed~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2ephys0x2egen0x2ereed0x7e(void) { setup_gr0x2ephys0x2egen0x2ereed_tilde(); }
