/**
 * @file phys_cpl_sympathetic_tilde.cpp
 * @brief gr.phys.cpl.sympathetic~ - reactive/resistive sympathetic coupler (multichannel)
 *
 * Inlet 0: multichannel signal (2..16 channels) + messages (reactive, resistive, cutoff, clear)
 * Inlet 1: float reactive coupling
 * Outlet 0: coupled multichannel signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <vector>

namespace {

class GrPhysCplSympathetic : public gramsci::phys::Box<GrPhysCplSympathetic> {
public:
    static constexpr const char* kName = "gr.phys.cpl.sympathetic~";
    static constexpr const char* kSummarySample = "  react 0.00  res 0.00";

    gramsci::phys::SympatheticCoupler dsp;
    double sr = 44100.0;
    int nch = 2;
    int blockSize = 64;
    std::vector<float> inScratch;
    std::vector<float> outScratch;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.reactive = std::clamp(v, -1.0f, 1.0f);
                else if (k == 1) dsp.resistive = std::clamp(v, 0.0f, 1.0f);
                else if (k == 2) dsp.cutoff = std::clamp(v, 80.0f, 18000.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        dsp.bridgeLP.setLowpass(static_cast<double>(dsp.cutoff), sr);
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysCplSympathetic*>(w[1]);
        auto* in = reinterpret_cast<const t_sample*>(w[2]);
        auto* out = reinterpret_cast<t_sample*>(w[3]);
        const int n = static_cast<int>(w[4]);
        const int ch = x->nch;

        std::array<const float*, gramsci::phys::SympatheticCoupler::kMaxChans> inPtrs{};
        std::array<float*, gramsci::phys::SympatheticCoupler::kMaxChans> outPtrs{};
        for (int c = 0; c < ch; ++c) {
            float* dstIn = x->inScratch.data() + c * n;
            const t_sample* src = in + c * n;
            for (int i = 0; i < n; ++i) dstIn[i] = static_cast<float>(src[i]);
            inPtrs[c] = dstIn;
            outPtrs[c] = x->outScratch.data() + c * n;
        }

        x->dsp.processBlock(inPtrs.data(), outPtrs.data(), ch, n);

        for (int c = 0; c < ch; ++c) {
            const float* srcOut = outPtrs[c];
            t_sample* dst = out + c * n;
            for (int i = 0; i < n; ++i) dst[i] = static_cast<t_sample>(srcOut[i]);
        }
        return w + 5;
    }

    void dspSetup(t_signal** sp) {
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            dsp.prepare(sr);
        }
        nch = std::clamp(static_cast<int>(sp[0]->s_nchans), 1, gramsci::phys::SympatheticCoupler::kMaxChans);
        blockSize = std::max(1, static_cast<int>(sp[0]->s_n));
        inScratch.resize(static_cast<size_t>(nch) * static_cast<size_t>(blockSize));
        outScratch.resize(static_cast<size_t>(nch) * static_cast<size_t>(blockSize));
        signal_setmultiout(&sp[1], nch);
        dsp_add(&GrPhysCplSympathetic::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("reactive", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if (key == "reactive" && num) dsp.reactive = std::clamp(v, -1.0f, 1.0f);
        else if (key == "resistive" && num) dsp.resistive = std::clamp(v, 0.0f, 1.0f);
        else if (key == "cutoff" && num) {
            dsp.cutoff = std::clamp(v, 80.0f, 18000.0f);
            dsp.bridgeLP.setLowpass(static_cast<double>(dsp.cutoff), sr);
        } else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Sympathetic Coupler");
        b.addFloat("Reactive coupling", "reactive", dsp.reactive, -1.0f, 1.0f);
        b.addFloat("Resistive coupling", "resistive", dsp.resistive, 0.0f, 1.0f);
        b.addFloat("Bridge cutoff (Hz)", "cutoff", dsp.cutoff, 80.0f, 18000.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  react %.2f  res %.2f", static_cast<double>(dsp.reactive), static_cast<double>(dsp.resistive));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2ecpl0x2esympathetic_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysCplSympathetic::registerClass("gr.phys.cpl.sympathetic~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2ephys0x2ecpl0x2esympathetic0x7e(void) { setup_gr0x2ephys0x2ecpl0x2esympathetic_tilde(); }
