/**
 * @file phys_gen_tilde.cpp
 * @brief gr.phys.gen~ - unified self-oscillating physical generator
 *
 * Modes (@mode): jet | singlereed (reed) | doublereed | freereed | lip (brass) | vocal
 * Smoothly crossfades between models using TwoSlotXfade (xfade <ms>, default 20 ms).
 *
 * Inlet 0: audio signal added to breath/driving pressure + messages:
 *          mode <name>, xfade <ms>, pressure <0..1.5>, emb <0.25..4>, offset <0..2.5>,
 *          stiff <0..1>, bright <0..1>, noise <0..3>, gain <v>, vib_rate <Hz>, vib_depth <0..1>,
 *          stop, clear
 * Outlet 0: 10-channel physical link signal (gr_phys_link.h)
 * Outlet 1: audio monitor / breath-noise signal
 */

#include "gr_phys.h"
#include "gr_phys_box.h"
#include "gr_phys_link.h"
#include "gr_wind.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>

namespace plink = gramsci::phys::link;
namespace wind = gramsci::phys::wind;

namespace {

enum class GenMode {
    Jet = 0,
    SingleReed = 1,
    DoubleReed = 2,
    FreeReed = 3,
    Lip = 4,
    Vocal = 5
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool parseGenMode(const std::string& s, GenMode& out) {
    if (s == "jet" || s == "flute" || s == "blow") { out = GenMode::Jet; return true; }
    if (s == "singlereed" || s == "reed") { out = GenMode::SingleReed; return true; }
    if (s == "doublereed") { out = GenMode::DoubleReed; return true; }
    if (s == "freereed") { out = GenMode::FreeReed; return true; }
    if (s == "lip" || s == "brass") { out = GenMode::Lip; return true; }
    if (s == "vocal" || s == "voice") { out = GenMode::Vocal; return true; }
    return false;
}

plink::SourceKind modeToSourceKind(GenMode m) {
    switch (m) {
        case GenMode::Jet: return plink::SourceKind::Jet;
        case GenMode::SingleReed: return plink::SourceKind::SingleReed;
        case GenMode::DoubleReed: return plink::SourceKind::DoubleReed;
        case GenMode::FreeReed: return plink::SourceKind::FreeReed;
        case GenMode::Lip: return plink::SourceKind::Lip;
        case GenMode::Vocal: return plink::SourceKind::Vocal;
    }
    return plink::SourceKind::None;
}

const char* genModeName(GenMode m) {
    static const char* const kNames[] = {"jet", "singlereed", "doublereed", "freereed", "lip", "vocal"};
    return kNames[std::clamp(static_cast<int>(m), 0, 5)];
}

}  // namespace

class GrPhysGen : public gramsci::phys::Box<GrPhysGen> {
public:
    static constexpr const char* kName = "gr.phys.gen~";
    static constexpr const char* kSummarySample = "  singlereed  p 0.00";

    GenMode mode = GenMode::Jet;
    GenMode prev_mode = GenMode::Jet;
    std::array<GenMode, 2> slot_mode{{GenMode::Jet, GenMode::Jet}};
    plink::TwoSlotXfade xfade;
    double xfade_ms = 20.0;

    double pressure = 0.0;
    double emb = 1.0;
    double offset = 0.28;
    double stiff = 0.4;
    double bright = 0.5;
    double noise = 1.0;
    double gain = 1.0;
    double vib_rate = 5.0;
    double vib_depth = 0.0;

    double sr = 44100.0;
    int block = 64;
    t_sample* in_vec = nullptr;
    t_sample* link_vec = nullptr;
    t_sample* audio_vec = nullptr;

    wind::Lowpass smooth;
    wind::Vibrato vib;
    wind::Turbulence turb;
    wind::Peak band;

    enum { kP1, kP2, kP3, kP4, kP5, kNumGlides };
    std::array<double, kNumGlides> now{};
    double glide = 1.0;
    bool primed = false;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        turb.rng.seed(0x6E710001u);
        prepare();
        parseCreation(
            [&](int, const t_atom& a) {
                if (a.a_type != A_SYMBOL) return;
                GenMode m;
                if (parseGenMode(stripAt(a.a_w.w_symbol->s_name), m)) mode = m;
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        prev_mode = mode;
        slot_mode = {{mode, mode}};
        xfade = plink::TwoSlotXfade{};
        boxSetup(p);
        portsInit(2);
        addMessageInlet();
    }

    void prepare() {
        smooth.set(25.0, sr);
        band.set(std::min(3500.0, 0.4 * sr), 0.8, 12.0, sr);
        glide = 1.0 - std::exp(-1.0 / (0.02 * sr));
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(this->stateMutex());
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            prepare();
        }
        block = sp[0]->s_n;
        signal_setmultiout(&sp[1], plink::kChannels);
        signal_setmultiout(&sp[2], 1);
        in_vec = sp[0]->s_vec;
        link_vec = sp[1]->s_vec;
        audio_vec = sp[2]->s_vec;
        dsp_add(&GrPhysGen::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPhysGen*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const double target[kNumGlides] = {
            emb,
            offset,
            stiff,
            noise,
            bright
        };
        if (!primed) {
            std::copy(target, target + kNumGlides, now.data());
            primed = true;
        }

        const int n = block;
        for (int i = 0; i < n; ++i) {
            const double mod = static_cast<double>(in_vec[i]);
            const double v = vib.next(vib_rate, sr);
            double drive = smooth.process(std::clamp(pressure + mod, 0.0, 1.5));
            drive *= 1.0 + vib_depth * 0.18 * v;

            for (int k = 0; k < kNumGlides; ++k) {
                now[k] += (target[k] - now[k]) * glide;
            }

            float g0 = 0.0f, g1 = 0.0f;
            xfade.nextGains(g0, g1);

            link_vec[plink::kTagChannel * n + i] = static_cast<t_sample>(plink::kTag);
            plink::write(link_vec, n, plink::kTypeA, i, static_cast<double>(static_cast<int>(modeToSourceKind(slot_mode[0]))));
            plink::write(link_vec, n, plink::kTypeB, i, static_cast<double>(static_cast<int>(modeToSourceKind(slot_mode[1]))));
            plink::write(link_vec, n, plink::kXfade, i, xfade.pos);
            plink::write(link_vec, n, plink::kDrive, i, drive);
            plink::write(link_vec, n, plink::kParam1, i, now[kP1]);
            plink::write(link_vec, n, plink::kParam2, i, now[kP2]);
            plink::write(link_vec, n, plink::kParam3, i, now[kP3]);
            plink::write(link_vec, n, plink::kParam4, i, now[kP4]);
            plink::write(link_vec, n, plink::kParam5, i, now[kP5]);

            const double hiss = band.process(turb.white()) * 0.015 * now[kP4] * std::sqrt(std::max(0.0, drive)) * gain;
            audio_vec[i] = static_cast<t_sample>(hiss);
        }
    }

    void onFloat(int, float f) {
        gramsci::StateLock lk(this->stateMutex());
        pressure = std::clamp(static_cast<double>(f), 0.0, 1.5);
        repaint(gramsci::LAYER_MAIN);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            setParam("pressure", argc, argv);
        }
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        auto clampArg = [&](double lo, double hi) {
            return std::clamp(static_cast<double>(atom_getfloat(argv)), lo, hi);
        };

        GenMode parsed;
        if (parseGenMode(key, parsed)) {
            switchMode(parsed);
            repaint(gramsci::LAYER_MAIN);
            return true;
        }

        if (key == "mode" && argc >= 1) {
            if (argv[0].a_type == A_FLOAT) {
                const int idx = std::clamp(static_cast<int>(atom_getfloat(argv)), 0, 5);
                switchMode(static_cast<GenMode>(idx));
            } else if (argv[0].a_type == A_SYMBOL) {
                const std::string m = stripAt(atom_getsymbol(argv)->s_name);
                if (parseGenMode(m, parsed)) {
                    switchMode(parsed);
                } else {
                    pd_error(&hdr.pd, "%s: unknown mode '%s'", kName, m.c_str());
                }
            }
        } else if (key == "xfade" && argc >= 1) {
            xfade_ms = clampArg(0.0, 2000.0);
        } else if ((key == "pressure" || key == "drive") && argc >= 1) {
            pressure = clampArg(0.0, 1.5);
        } else if ((key == "emb" || key == "embouchure") && argc >= 1) {
            emb = clampArg(0.25, 4.0);
        } else if (key == "offset" && argc >= 1) {
            offset = clampArg(0.0, 2.5);
        } else if (key == "stiff" && argc >= 1) {
            stiff = clampArg(0.0, 1.0);
        } else if ((key == "bright" || key == "cutoff") && argc >= 1) {
            bright = clampArg(0.0, 1.0);
        } else if (key == "noise" && argc >= 1) {
            noise = clampArg(0.0, 3.0);
        } else if (key == "gain" && argc >= 1) {
            gain = clampArg(0.0, 8.0);
        } else if (key == "vib_rate" && argc >= 1) {
            vib_rate = clampArg(0.1, 20.0);
        } else if (key == "vib_depth" && argc >= 1) {
            vib_depth = clampArg(0.0, 1.0);
        } else if (key == "stop") {
            pressure = 0.0;
        } else if (key == "clear") {
            pressure = 0.0;
            smooth.reset();
            band.reset();
            primed = false;
        } else {
            return false;
        }

        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Generator");
        b.addCombo("Mode", "mode", static_cast<int>(mode),
                   {"jet", "singlereed", "doublereed", "freereed", "lip", "vocal"});
        b.addFloat("Mode crossfade (ms)", "xfade", static_cast<float>(xfade_ms), 0.0f, 2000.0f);
        b.addFloat("Driving pressure", "pressure", static_cast<float>(pressure), 0.0f, 1.5f);
        b.addFloat("Embouchure", "emb", static_cast<float>(emb), 0.25f, 4.0f);
        b.addFloat("Offset", "offset", static_cast<float>(offset), 0.0f, 2.5f);
        b.addFloat("Stiffness", "stiff", static_cast<float>(stiff), 0.0f, 1.0f);
        b.addFloat("Brightness", "bright", static_cast<float>(bright), 0.0f, 1.0f);
        b.addFloat("Noise", "noise", static_cast<float>(noise), 0.0f, 3.0f);
        b.section("Vibrato & Output");
        b.addFloat("Vibrato rate (Hz)", "vib_rate", static_cast<float>(vib_rate), 0.1f, 20.0f);
        b.addFloat("Vibrato depth", "vib_depth", static_cast<float>(vib_depth), 0.0f, 1.0f);
        b.addFloat("Monitor gain", "gain", static_cast<float>(gain), 0.0f, 8.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %s  p %.2f", genModeName(mode), pressure);
    }

private:
    void switchMode(GenMode newMode) {
        if (newMode == mode) return;
        prev_mode = mode;
        mode = newMode;
        const int targetSlot = (xfade.current == 0) ? 1 : 0;
        slot_mode[targetSlot] = newMode;
        slot_mode[1 - targetSlot] = prev_mode;
        xfade.triggerTo(targetSlot, xfade_ms, sr);
    }
};

extern "C" void setup_gr0x2ephys0x2egen_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysGen::registerClass("gr.phys.gen~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2ephys0x2egen0x7e(void) { setup_gr0x2ephys0x2egen_tilde(); }
