/**
 * @file phys_tx_pickup_tilde.cpp
 * @brief gr.phys.tx.pickup~ - magnetic / piezo pickup transducer
 *
 * Inlet 0: vibration signal + messages (position, tone, drive, level, clear)
 * Inlet 1: float position (0..1)
 * Outlet 0: pickup output signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysTxPickup : public gramsci::phys::Box<GrPhysTxPickup> {
public:
    static constexpr const char* kName = "gr.phys.tx.pickup~";
    static constexpr const char* kSummarySample = "  pos 0.00  drv 0.00";

    gramsci::phys::PickupTransducer dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.position = std::clamp(v, 0.0f, 1.0f);
                else if (k == 1) dsp.tone = std::clamp(v, 80.0f, 18000.0f);
                else if (k == 2) dsp.drive = std::clamp(v, 0.1f, 8.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        dsp.lp.setLowpass(static_cast<double>(dsp.tone), sr);
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysTxPickup*>(w[1]);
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
        dsp_add(&GrPhysTxPickup::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("position", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if ((key == "position" || key == "pos") && num) dsp.position = std::clamp(v, 0.0f, 1.0f);
        else if ((key == "tone" || key == "cutoff") && num) {
            dsp.tone = std::clamp(v, 80.0f, 18000.0f);
            dsp.lp.setLowpass(static_cast<double>(dsp.tone), sr);
        } else if (key == "drive" && num) dsp.drive = std::clamp(v, 0.1f, 8.0f);
        else if (key == "level" && num) dsp.level = std::clamp(v, 0.0f, 4.0f);
        else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Pickup Transducer");
        b.addFloat("Position", "position", dsp.position, 0.0f, 1.0f);
        b.addFloat("Tone cutoff (Hz)", "tone", dsp.tone, 80.0f, 18000.0f);
        b.addFloat("Drive", "drive", dsp.drive, 0.1f, 8.0f);
        b.addFloat("Level", "level", dsp.level, 0.0f, 4.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  pos %.2f  drv %.2f", static_cast<double>(dsp.position), static_cast<double>(dsp.drive));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2etx0x2epickup_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysTxPickup::registerClass("gr.phys.tx.pickup~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2etx0x2epickup0x7e(void) { setup_gr0x2ephys0x2etx0x2epickup_tilde(); }
