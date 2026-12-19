/**
 * @file phys_med_tilde.cpp
 * @brief gr.phys.med~ - unified physical mediator (bow, hammer, plectrum, contact)
 *
 * Modes (@mode): bow | hammer | plectrum | contact
 * Smoothly crossfades between mediator models using TwoSlotXfade (xfade <ms>, default 20 ms).
 * In steady state, only the active slot runs.
 *
 * Inlet 0: audio/velocity signal + messages:
 *          mode <name>, xfade <ms>, pressure <v>, vel <v>, force <v>, stiff <0..1>,
 *          damp <0..1>, break <v>, gap <v>, amp <v>, clear, bang, float
 * Outlet 0: excitation / interaction force signal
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

enum class MedMode {
    Bow = 0,
    Hammer = 1,
    Plectrum = 2,
    Contact = 3
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool parseMedMode(const std::string& s, MedMode& out) {
    if (s == "bow") { out = MedMode::Bow; return true; }
    if (s == "hammer" || s == "mallet") { out = MedMode::Hammer; return true; }
    if (s == "plectrum" || s == "pluck") { out = MedMode::Plectrum; return true; }
    if (s == "contact" || s == "rattle") { out = MedMode::Contact; return true; }
    return false;
}

const char* medModeName(MedMode m) {
    static const char* const kNames[] = {"bow", "hammer", "plectrum", "contact"};
    return kNames[std::clamp(static_cast<int>(m), 0, 3)];
}

struct MedSlot {
    gramsci::phys::BowExciter bow;
    gramsci::phys::MalletVoice mallet;
    gramsci::phys::PluckVoice pluck;
    gramsci::phys::OnePole lp;
    float prevIn = 0.0f;
    float plecDisp = 0.0f;
    bool plecEngaged = true;

    void init(double sr, uint32_t seedOffset) {
        bow.init(sr, 20.0, 0x51A7BEEFu + seedOffset);
        mallet.init(sr, 0x13579BDFu + seedOffset);
        mallet.active = false;
        pluck.init(sr, 0x2468ACE1u + seedOffset);
        pluck.active = false;
        lp.reset();
        lp.setLowpass(4500.0, sr);
        prevIn = 0.0f;
        plecDisp = 0.0f;
        plecEngaged = true;
    }

    void reset() {
        mallet.active = false;
        pluck.active = false;
        lp.reset();
        prevIn = 0.0f;
        plecDisp = 0.0f;
        plecEngaged = true;
    }
};

}  // namespace

class GrPhysMed : public gramsci::phys::Box<GrPhysMed> {
public:
    static constexpr const char* kName = "gr.phys.med~";
    static constexpr const char* kSummarySample = "  plectrum  f 0.00";

    MedMode mode = MedMode::Bow;
    MedMode prev_mode = MedMode::Bow;
    std::array<MedMode, 2> slot_mode{{MedMode::Bow, MedMode::Bow}};
    plink::TwoSlotXfade xfade;
    double xfade_ms = 20.0;

    double pressure = 0.5;
    double vel = 0.25;
    double force = 0.5;
    double stiff = 0.5;
    double damp = 0.25;
    double break_force = 0.6;
    double gap = 0.0;
    double amp = 1.0;

    double sr = 44100.0;
    int block = 64;
    t_sample* in_vec = nullptr;
    t_sample* out_vec = nullptr;
    std::array<MedSlot, 2> slots;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        slots[0].init(sr, 0u);
        slots[1].init(sr, 0x10101u);
        parseCreation(
            [&](int, const t_atom& a) {
                if (a.a_type != A_SYMBOL) return;
                MedMode m;
                if (parseMedMode(stripAt(a.a_w.w_symbol->s_name), m)) mode = m;
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        prev_mode = mode;
        slot_mode = {{mode, mode}};
        xfade = plink::TwoSlotXfade{};
        boxSetup(p);
        portsInit(1);
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(this->stateMutex());
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            slots[0].init(sr, 0u);
            slots[1].init(sr, 0x10101u);
        }
        block = sp[0]->s_n;
        in_vec = sp[0]->s_vec;
        out_vec = sp[1]->s_vec;
        dsp_add(&GrPhysMed::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPhysMed*>(w[1])->perform();
        return w + 2;
    }

    float processSlot(MedSlot& sl, MedMode m, float s0) {
        const float pr = static_cast<float>(pressure);
        const float vl = static_cast<float>(vel);
        const float fc = static_cast<float>(force);
        const float st = static_cast<float>(stiff);
        const float dp = static_cast<float>(damp);
        const float brk = static_cast<float>(break_force);
        const float gp = static_cast<float>(gap);
        const float g = static_cast<float>(amp);

        const float inVel = (s0 - sl.prevIn) * static_cast<float>(sr) * 0.0005f;
        sl.prevIn = s0;

        if (m == MedMode::Bow) {
            const float effVel = (std::fabs(s0) > 1e-5f) ? s0 : vl;
            const float effForce = std::max(0.0f, std::max(pr, fc));
            return sl.bow.process(effVel, effForce, 0.0f, 1.0f + st * 12.0f, 1.0f - 0.5f * dp, -1.0f) * g;
        }
        if (m == MedMode::Hammer) {
            float y = sl.mallet.active ? sl.mallet.nextSample() : 0.0f;
            const float comp = std::max(0.0f, (s0 + vl * 0.2f) - gp);
            if (comp > 0.0f) {
                const float k = 0.5f + 2.5f * st;
                const float fContact = k * std::pow(comp, 1.0f + 1.5f * st) * std::max(0.0f, 1.0f + dp * inVel);
                y += gramsci::phys::softLimit(fContact, 0.95f);
            }
            return sl.lp.processLP(y) * g;
        }
        if (m == MedMode::Plectrum) {
            float y = sl.pluck.active ? sl.pluck.nextSample() : 0.0f;
            const float delta = (s0 - gp) - sl.plecDisp;
            if (sl.plecEngaged) {
                if (std::fabs(delta) >= brk) {
                    sl.plecEngaged = false;
                } else {
                    const float k = 0.4f + 2.0f * st;
                    y += k * delta;
                }
            } else {
                sl.plecDisp += (s0 - sl.plecDisp) * (0.02f + 0.15f * dp);
                if (std::fabs(delta) < brk * 0.25f) sl.plecEngaged = true;
            }
            return gramsci::phys::softLimit(y * g, 0.95f);
        }
        // Contact
        const float pen = s0 - gp;
        if (pen <= 0.0f) return 0.0f;
        const float k = 0.6f + 3.0f * st;
        const float fContact = k * std::pow(pen, 1.0f + st) - dp * 0.35f * inVel;
        return gramsci::phys::softLimit(fContact * g, 0.95f);
    }

    void perform() {
        const int n = block;
        for (int i = 0; i < n; ++i) {
            const float s0 = static_cast<float>(in_vec[i]);
            const bool run0 = xfade.runSlot0();
            const bool run1 = xfade.runSlot1();
            float g0 = 0.0f, g1 = 0.0f;
            xfade.nextGains(g0, g1);

            float y = 0.0f;
            if (run0) y += g0 * processSlot(slots[0], slot_mode[0], s0);
            if (run1) y += g1 * processSlot(slots[1], slot_mode[1], s0);
            out_vec[i] = static_cast<t_sample>(y);
        }
    }

    void onBang(int) {
        gramsci::StateLock lk(this->stateMutex());
        MedSlot& sl = slots[xfade.current];
        if (mode == MedMode::Hammer) {
            sl.mallet.trigger(static_cast<float>(std::max(0.05, force * amp)),
                              static_cast<float>(stiff * 2.0), 1.0f, sr);
        } else if (mode == MedMode::Plectrum) {
            sl.pluck.trigger(static_cast<float>(std::max(0.05, force * amp)),
                             static_cast<float>(1.0 + (1.0 - stiff) * 8.0),
                             static_cast<float>(1.0 - damp * 0.7), sr);
        } else {
            sl.mallet.trigger(static_cast<float>(std::max(0.05, force * amp)),
                              static_cast<float>(stiff * 2.0), 0.5f, sr);
        }
    }

    void onFloat(int, float f) {
        gramsci::StateLock lk(this->stateMutex());
        if (mode == MedMode::Hammer || mode == MedMode::Plectrum) {
            if (f > 0.0f) {
                force = std::clamp(static_cast<double>(f), 0.0, 4.0);
                onBang(0);
            }
        } else {
            vel = std::clamp(static_cast<double>(f), -2.0, 2.0);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        auto clampArg = [&](double lo, double hi) {
            return std::clamp(static_cast<double>(atom_getfloat(argv)), lo, hi);
        };

        MedMode parsed;
        if (parseMedMode(key, parsed)) {
            switchMode(parsed);
            repaint(gramsci::LAYER_MAIN);
            return true;
        }

        if (key == "mode" && argc >= 1) {
            if (argv[0].a_type == A_FLOAT) {
                const int idx = std::clamp(static_cast<int>(atom_getfloat(argv)), 0, 3);
                switchMode(static_cast<MedMode>(idx));
            } else if (argv[0].a_type == A_SYMBOL) {
                const std::string m = stripAt(atom_getsymbol(argv)->s_name);
                if (parseMedMode(m, parsed)) {
                    switchMode(parsed);
                } else {
                    pd_error(&hdr.pd, "%s: unknown mode '%s'", kName, m.c_str());
                }
            }
        } else if (key == "xfade" && argc >= 1) {
            xfade_ms = clampArg(0.0, 2000.0);
        } else if (key == "pressure" && argc >= 1) {
            pressure = clampArg(0.0, 40.0);
        } else if (key == "vel" && argc >= 1) {
            vel = clampArg(-2.0, 2.0);
        } else if (key == "force" && argc >= 1) {
            force = clampArg(0.0, 40.0);
        } else if (key == "stiff" && argc >= 1) {
            stiff = clampArg(0.0, 1.0);
        } else if (key == "damp" && argc >= 1) {
            damp = clampArg(0.0, 1.0);
        } else if (key == "break" && argc >= 1) {
            break_force = clampArg(0.01, 10.0);
        } else if (key == "gap" && argc >= 1) {
            gap = clampArg(-1.0, 1.0);
        } else if (key == "amp" && argc >= 1) {
            amp = clampArg(0.0, 8.0);
        } else if (key == "clear") {
            slots[0].reset();
            slots[1].reset();
            vel = 0.0;
        } else {
            return false;
        }

        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Mediator");
        b.addCombo("Mode", "mode", static_cast<int>(mode), {"bow", "hammer", "plectrum", "contact"});
        b.addFloat("Mode crossfade (ms)", "xfade", static_cast<float>(xfade_ms), 0.0f, 2000.0f);
        b.addFloat("Pressure", "pressure", static_cast<float>(pressure), 0.0f, 40.0f);
        b.addFloat("Velocity", "vel", static_cast<float>(vel), -2.0f, 2.0f);
        b.addFloat("Force", "force", static_cast<float>(force), 0.0f, 40.0f);
        b.addFloat("Stiffness", "stiff", static_cast<float>(stiff), 0.0f, 1.0f);
        b.addFloat("Damping", "damp", static_cast<float>(damp), 0.0f, 1.0f);
        b.addFloat("Breaking force (plectrum)", "break", static_cast<float>(break_force), 0.01f, 10.0f);
        b.addFloat("Gap", "gap", static_cast<float>(gap), -1.0f, 1.0f);
        b.addFloat("Amplitude", "amp", static_cast<float>(amp), 0.0f, 8.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %s  f %.2f", medModeName(mode), force);
    }

private:
    void switchMode(MedMode newMode) {
        if (newMode == mode) return;
        prev_mode = mode;
        mode = newMode;
        const int targetSlot = (xfade.current == 0) ? 1 : 0;
        slot_mode[targetSlot] = newMode;
        slot_mode[1 - targetSlot] = prev_mode;
        xfade.triggerTo(targetSlot, xfade_ms, sr);
    }
};

extern "C" void setup_gr0x2ephys0x2emed_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysMed::registerClass("gr.phys.med~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2emed0x7e(void) { setup_gr0x2ephys0x2emed_tilde(); }
