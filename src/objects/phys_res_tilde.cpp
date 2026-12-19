/**
 * @file phys_res_tilde.cpp
 * @brief gr.phys.res~ - unified physical resonator (string, bar, bore, plate, modal, cavity, fdn)
 *
 * Modes (@mode / @type): string | bar | bore | plate | modal | cavity | fdn
 * Smoothly crossfades between resonator models using TwoSlotXfade (xfade <ms>, default 20 ms).
 * In steady state, only the active slot runs (runSlot0() / runSlot1()).
 *
 * Inlet 0: excitation audio signal + messages:
 *          mode <name>, type <name>, freq <Hz>, decay <sec>, damp <0..1>,
 *          bright <0..1>, stiff <0..1>, xfade <ms>, gain <v>, clear
 * Inlet 1: float frequency (Hz)
 * Outlet 0: resonated audio signal
 */

#include "gr_phys.h"
#include "gr_phys_box.h"
#include "gr_phys_link.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>

namespace plink = gramsci::phys::link;

namespace {

enum class ResMode {
    String = 0,
    Bar = 1,
    Bore = 2,
    Plate = 3,
    Modal = 4,
    Cavity = 5,
    Fdn = 6
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool parseResMode(const std::string& s, ResMode& out) {
    if (s == "string") { out = ResMode::String; return true; }
    if (s == "bar" || s == "beam") { out = ResMode::Bar; return true; }
    if (s == "bore" || s == "tube" || s == "pipe") { out = ResMode::Bore; return true; }
    if (s == "plate" || s == "membrane") { out = ResMode::Plate; return true; }
    if (s == "modal") { out = ResMode::Modal; return true; }
    if (s == "cavity" || s == "helmholtz") { out = ResMode::Cavity; return true; }
    if (s == "fdn" || s == "body") { out = ResMode::Fdn; return true; }
    return false;
}

const char* resModeName(ResMode m) {
    static const char* const kNames[] = {"string", "bar", "bore", "plate", "modal", "cavity", "fdn"};
    return kNames[std::clamp(static_cast<int>(m), 0, 6)];
}

struct ResSlot {
    static constexpr int kBarModes = 8;
    static constexpr int kPlateModes = 16;
    static constexpr int kModalModes = 16;
    static constexpr int kCavityModes = 3;

    // Waveguide (string / bore)
    gramsci::phys::FracDelayLagrange3 delay;
    gramsci::phys::LossFilterC1C3 loss;
    gramsci::phys::DispersionAllpass disp;
    gramsci::phys::OnePole lp;
    gramsci::phys::OnePole dcLp;
    double delaySamples = 200.0;

    // Modal banks (bar / plate / modal / cavity)
    std::array<gramsci::phys::ModalResonator, kBarModes> barModes;
    std::array<gramsci::phys::ModalResonator, kPlateModes> plateModes;
    std::array<gramsci::phys::ModalResonator, kModalModes> modalModes;
    std::array<gramsci::phys::ModalResonator, kCavityModes> cavityModes;
    gramsci::phys::BiquadBPF cavityBPF;

    // FDN
    gramsci::phys::BodyFDN fdn;

    void reset() {
        delay.reset();
        loss.reset();
        disp.reset();
        lp.reset();
        dcLp.reset();
        for (auto& m : barModes) m.reset();
        for (auto& m : plateModes) m.reset();
        for (auto& m : modalModes) m.reset();
        for (auto& m : cavityModes) m.reset();
        cavityBPF.reset();
        fdn.reset();
    }

    void configure(ResMode mode, double sr, double freq, double decay, double damp, double bright, double stiff) {
        if (sr <= 0.0) return;
        const double f = std::clamp(freq, 20.0, 0.42 * sr);
        const double dec = std::clamp(decay, 0.02, 30.0);
        const double dmp = std::clamp(damp, 0.0, 1.0);
        const double br = std::clamp(bright, 0.0, 1.0);
        const double st = std::clamp(stiff, 0.0, 1.0);
        const double hfLoss = std::clamp(dmp * (1.15 - 0.55 * br), 0.0, 0.98);

        if (mode == ResMode::String) {
            disp.setStiffness(st);
            const double period = sr / f;
            const double dispDel = disp.phaseDelayAt(f, sr);
            delaySamples = std::max(2.0, period - dispDel - 0.5);
            loss.configure(delaySamples, dec, hfLoss, sr);
            lp.setLowpass(1200.0 + 14000.0 * br, sr);
            dcLp.setLowpass(12.0, sr);
            return;
        }

        if (mode == ResMode::Bore) {
            const double halfPeriod = 0.5 * sr / f;
            delaySamples = std::max(2.0, halfPeriod - 0.5);
            loss.configure(delaySamples * 2.0, dec, hfLoss, sr);
            lp.setLowpass(800.0 + 10000.0 * br, sr);
            dcLp.setLowpass(15.0, sr);
            return;
        }

        if (mode == ResMode::Bar) {
            static constexpr std::array<double, kBarModes> kBarRatios = {
                1.0, 2.756, 5.404, 8.933, 13.344, 18.64, 24.81, 31.87
            };
            for (int i = 0; i < kBarModes; ++i) {
                const double r = kBarRatios[static_cast<size_t>(i)] * (1.0 + 0.08 * st * i);
                const double mf = f * r;
                const double mDec = dec / (1.0 + dmp * 1.6 * static_cast<double>(i));
                const double mGain = (0.45 / (1.0 + 0.35 * i)) * (0.4 + 0.6 * std::pow(br, 0.25 * i));
                barModes[static_cast<size_t>(i)].configure(mf, mDec, mGain, sr);
            }
            return;
        }

        if (mode == ResMode::Plate) {
            const double aspect = 1.13 + 0.45 * st;
            int idx = 0;
            for (int m = 1; m <= 4; ++m) {
                for (int n = 1; n <= 4; ++n) {
                    const double ratio = (m * m + aspect * n * n) / (1.0 + aspect);
                    const double mf = f * ratio;
                    const double mDec = dec / (1.0 + dmp * 0.8 * (ratio - 1.0));
                    const double mGain = (0.35 / std::sqrt(ratio)) * (0.35 + 0.65 * br);
                    plateModes[static_cast<size_t>(idx++)].configure(mf, mDec, mGain, sr);
                }
            }
            return;
        }

        if (mode == ResMode::Modal) {
            for (int i = 0; i < kModalModes; ++i) {
                const double k = static_cast<double>(i + 1);
                const double inharm = std::sqrt(1.0 + st * 0.025 * k * k);
                const double mf = f * k * inharm;
                const double mDec = dec / (1.0 + dmp * 0.65 * static_cast<double>(i));
                const double mGain = (0.4 / std::pow(k, 0.65)) * (0.35 + 0.65 * std::pow(br, 0.15 * i));
                modalModes[static_cast<size_t>(i)].configure(mf, mDec, mGain, sr);
            }
            return;
        }

        if (mode == ResMode::Cavity) {
            static constexpr std::array<double, kCavityModes> kCavRatios = {1.0, 1.58, 2.24};
            for (int i = 0; i < kCavityModes; ++i) {
                const double mf = f * kCavRatios[static_cast<size_t>(i)] * (1.0 + 0.05 * st * i);
                const double mDec = dec / (1.0 + dmp * 1.4 * static_cast<double>(i));
                const double mGain = 0.55 / (1.0 + 0.5 * static_cast<double>(i));
                cavityModes[static_cast<size_t>(i)].configure(mf, mDec, mGain, sr);
            }
            cavityBPF.setBandpass(f, 2.5 + 8.0 * (1.0 - dmp), sr);
            lp.setLowpass(600.0 + 8000.0 * br, sr);
            return;
        }

        // Fdn
        const double size = std::clamp(220.0 / f, 0.15, 6.0);
        fdn.configure(sr, size, dec, hfLoss);
    }

    float process(ResMode mode, float x, double stiff) {
        if (mode == ResMode::String) {
            const float d = delay.read(delaySamples);
            const float fb = loss.process(disp.process(d));
            delay.push(gramsci::phys::softLimit(x + fb, 0.98f));
            const float y = lp.processLP(fb);
            return gramsci::phys::flushDenormal(y - dcLp.processLP(y));
        }

        if (mode == ResMode::Bore) {
            const float d = delay.read(delaySamples);
            const float pol = -1.0f + 0.35f * static_cast<float>(stiff);
            const float fb = loss.process(d) * pol;
            delay.push(gramsci::phys::softLimit(x + fb, 0.98f));
            const float rad = lp.processLP(d - fb);
            return gramsci::phys::flushDenormal(rad - dcLp.processLP(rad));
        }

        if (mode == ResMode::Bar) {
            float sum = 0.0f;
            for (auto& m : barModes) sum += m.process(x);
            return gramsci::phys::softLimit(sum, 0.95f);
        }

        if (mode == ResMode::Plate) {
            float sum = 0.0f;
            for (auto& m : plateModes) sum += m.process(x);
            return gramsci::phys::softLimit(sum * 0.55f, 0.95f);
        }

        if (mode == ResMode::Modal) {
            float sum = 0.0f;
            for (auto& m : modalModes) sum += m.process(x);
            return gramsci::phys::softLimit(sum * 0.55f, 0.95f);
        }

        if (mode == ResMode::Cavity) {
            float sum = cavityBPF.process(x) * 0.45f;
            for (auto& m : cavityModes) sum += m.process(x);
            return gramsci::phys::softLimit(lp.processLP(sum), 0.95f);
        }

        // Fdn
        float outL = 0.0f, outR = 0.0f;
        fdn.processSample(x, x * 0.85f, outL, outR);
        return gramsci::phys::softLimit(0.5f * (outL + outR), 0.95f);
    }
};

}  // namespace

class GrPhysRes : public gramsci::phys::Box<GrPhysRes> {
public:
    static constexpr const char* kName = "gr.phys.res~";
    static constexpr const char* kSummarySample = "  string  220.0 Hz";

    ResMode mode = ResMode::String;
    ResMode prev_mode = ResMode::String;
    std::array<ResMode, 2> slot_mode{{ResMode::String, ResMode::String}};
    plink::TwoSlotXfade xfade;
    double xfade_ms = 20.0;

    double freq = 220.0;
    double decay = 2.5;
    double damp = 0.25;
    double bright = 0.65;
    double stiff = 0.15;
    double gain = 1.0;

    double sr = 44100.0;
    int block = 64;
    t_sample* in_vec = nullptr;
    t_sample* out_vec = nullptr;
    std::array<ResSlot, 2> slots;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type == A_SYMBOL) {
                    ResMode m;
                    if (parseResMode(stripAt(a.a_w.w_symbol->s_name), m)) mode = m;
                } else if (a.a_type == A_FLOAT && k == 0) {
                    freq = std::clamp(static_cast<double>(a.a_w.w_float), 20.0, 12000.0);
                }
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        prev_mode = mode;
        slot_mode = {{mode, mode}};
        xfade = plink::TwoSlotXfade{};
        configureAll();
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    void configureSlot(int idx) {
        slots[idx].configure(slot_mode[idx], sr, freq, decay, damp, bright, stiff);
    }

    void configureAll() {
        configureSlot(0);
        configureSlot(1);
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(this->stateMutex());
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            slots[0].reset();
            slots[1].reset();
        }
        configureAll();
        block = sp[0]->s_n;
        in_vec = sp[0]->s_vec;
        out_vec = sp[1]->s_vec;
        dsp_add(&GrPhysRes::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPhysRes*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const int n = block;
        const float g = static_cast<float>(gain);
        for (int i = 0; i < n; ++i) {
            const float x = static_cast<float>(in_vec[i]);
            const bool run0 = xfade.runSlot0();
            const bool run1 = xfade.runSlot1();
            float g0 = 0.0f, g1 = 0.0f;
            xfade.nextGains(g0, g1);

            float y = 0.0f;
            if (run0) y += g0 * slots[0].process(slot_mode[0], x, stiff);
            if (run1) y += g1 * slots[1].process(slot_mode[1], x, stiff);
            out_vec[i] = static_cast<t_sample>(y * g);
        }
    }

    void onFloat(int, float f) {
        gramsci::StateLock lk(this->stateMutex());
        freq = std::clamp(static_cast<double>(f), 20.0, 12000.0);
        configureAll();
        repaint(gramsci::LAYER_MAIN);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            setParam("freq", argc, argv);
        }
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        auto clampArg = [&](double lo, double hi) {
            return std::clamp(static_cast<double>(atom_getfloat(argv)), lo, hi);
        };

        ResMode parsed;
        if (parseResMode(key, parsed)) {
            switchMode(parsed);
            repaint(gramsci::LAYER_MAIN);
            return true;
        }

        if ((key == "mode" || key == "type") && argc >= 1) {
            if (argv[0].a_type == A_FLOAT) {
                const int idx = std::clamp(static_cast<int>(atom_getfloat(argv)), 0, 6);
                switchMode(static_cast<ResMode>(idx));
            } else if (argv[0].a_type == A_SYMBOL) {
                const std::string m = stripAt(atom_getsymbol(argv)->s_name);
                if (parseResMode(m, parsed)) {
                    switchMode(parsed);
                } else {
                    pd_error(&hdr.pd, "%s: unknown mode '%s'", kName, m.c_str());
                }
            }
        } else if (key == "xfade" && argc >= 1) {
            xfade_ms = clampArg(0.0, 2000.0);
        } else if (key == "freq" && argc >= 1) {
            freq = clampArg(20.0, 12000.0);
            configureAll();
        } else if (key == "note" && argc >= 1) {
            const double midi = static_cast<double>(atom_getfloat(argv));
            freq = std::clamp(440.0 * std::pow(2.0, (midi - 69.0) / 12.0), 20.0, 12000.0);
            configureAll();
        } else if (key == "decay" && argc >= 1) {
            decay = clampArg(0.02, 30.0);
            configureAll();
        } else if (key == "damp" && argc >= 1) {
            damp = clampArg(0.0, 1.0);
            configureAll();
        } else if (key == "bright" && argc >= 1) {
            bright = clampArg(0.0, 1.0);
            configureAll();
        } else if (key == "stiff" && argc >= 1) {
            stiff = clampArg(0.0, 1.0);
            configureAll();
        } else if ((key == "gain" || key == "amp") && argc >= 1) {
            gain = clampArg(0.0, 8.0);
        } else if (key == "clear") {
            slots[0].reset();
            slots[1].reset();
        } else {
            return false;
        }

        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Resonator");
        b.addCombo("Mode", "mode", static_cast<int>(mode),
                   {"string", "bar", "bore", "plate", "modal", "cavity", "fdn"});
        b.addFloat("Mode crossfade (ms)", "xfade", static_cast<float>(xfade_ms), 0.0f, 2000.0f);
        b.addFloat("Frequency (Hz)", "freq", static_cast<float>(freq), 20.0f, 12000.0f);
        b.addFloat("MIDI note", "note", static_cast<float>(69.0 + 12.0 * std::log2(std::max(20.0, freq) / 440.0)), 12.0f, 120.0f);
        b.addFloat("Decay (s)", "decay", static_cast<float>(decay), 0.02f, 30.0f);
        b.addFloat("Damping", "damp", static_cast<float>(damp), 0.0f, 1.0f);
        b.addFloat("Brightness", "bright", static_cast<float>(bright), 0.0f, 1.0f);
        b.addFloat("Stiffness", "stiff", static_cast<float>(stiff), 0.0f, 1.0f);
        b.addFloat("Gain", "gain", static_cast<float>(gain), 0.0f, 8.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %s  %.1f Hz", resModeName(mode), freq);
    }

private:
    void switchMode(ResMode newMode) {
        if (newMode == mode) return;
        prev_mode = mode;
        mode = newMode;
        const int targetSlot = (xfade.current == 0) ? 1 : 0;
        slot_mode[targetSlot] = newMode;
        slot_mode[1 - targetSlot] = prev_mode;
        slots[targetSlot].reset();
        configureSlot(targetSlot);
        xfade.triggerTo(targetSlot, xfade_ms, sr);
    }
};

extern "C" void setup_gr0x2ephys0x2eres_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysRes::registerClass("gr.phys.res~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eres0x7e(void) { setup_gr0x2ephys0x2eres_tilde(); }
