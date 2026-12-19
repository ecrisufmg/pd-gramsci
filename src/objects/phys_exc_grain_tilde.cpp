/**
 * @file phys_exc_grain_tilde.cpp
 * @brief gr.phys.exc.grain~ - stochastic grain / impulse exciter
 *
 * Inlet 0: rate modulation signal + messages (bang, float, rate, duration, pitch, color, jitter, amp, clear)
 * Inlet 1: float rate (Hz)
 * Outlet 0: excitation signal
 */

#include "gr_phys_box.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

class GrPhysExcGrain : public gramsci::phys::Box<GrPhysExcGrain> {
public:
    static constexpr const char* kName = "gr.phys.exc.grain~";
    static constexpr const char* kSummarySample = "  rate 000.0  dur 000.0";

    gramsci::phys::GrainExciter dsp;
    double sr = 44100.0;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        dsp.prepare(sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type != A_FLOAT) return;
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) dsp.rate = std::clamp(v, 0.0f, 500.0f);
                else if (k == 1) dsp.durationMs = std::clamp(v, 0.5f, 500.0f);
                else if (k == 2) dsp.pitchHz = std::clamp(v, 20.0f, 12000.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysExcGrain*>(w[1]);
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
        dsp_add(&GrPhysExcGrain::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onBang(int) { dsp.trigger(1.0f); }

    void onFloat(int, float f) {
        if (f > 0.0f) dsp.trigger(f);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("rate", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if (key == "rate" && num) dsp.rate = std::clamp(v, 0.0f, 500.0f);
        else if ((key == "duration" || key == "dur") && num) dsp.durationMs = std::clamp(v, 0.5f, 500.0f);
        else if (key == "pitch" && num) dsp.pitchHz = std::clamp(v, 20.0f, 12000.0f);
        else if (key == "note" && num) {
            const double hz = 440.0 * std::pow(2.0, (static_cast<double>(v) - 69.0) / 12.0);
            dsp.pitchHz = std::clamp(static_cast<float>(hz), 20.0f, 12000.0f);
        }
        else if (key == "color" && num) dsp.color = std::clamp(v, 0.0f, 1.0f);
        else if (key == "jitter" && num) dsp.jitter = std::clamp(v, 0.0f, 1.0f);
        else if (key == "amp" && num) dsp.amp = std::clamp(v, 0.0f, 4.0f);
        else if (key == "trigger") dsp.trigger(num ? std::max(0.0f, v) : 1.0f);
        else if (key == "clear") dsp.reset();
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Grain Exciter");
        b.addFloat("Rate (Hz)", "rate", dsp.rate, 0.0f, 500.0f);
        b.addFloat("Duration (ms)", "duration", dsp.durationMs, 0.5f, 500.0f);
        b.addFloat("Pitch (Hz)", "pitch", dsp.pitchHz, 20.0f, 12000.0f);
        b.addFloat("Color (0 sine .. 1 noise)", "color", dsp.color, 0.0f, 1.0f);
        b.addFloat("Jitter", "jitter", dsp.jitter, 0.0f, 1.0f);
        b.addFloat("Amplitude", "amp", dsp.amp, 0.0f, 4.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  rate %.1f  dur %.1f", static_cast<double>(dsp.rate), static_cast<double>(dsp.durationMs));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eexc0x2egrain_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysExcGrain::registerClass("gr.phys.exc.grain~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eexc0x2egrain0x7e(void) { setup_gr0x2ephys0x2eexc0x2egrain_tilde(); }
