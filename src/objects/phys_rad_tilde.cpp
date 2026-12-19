/**
 * @file phys_rad_tilde.cpp
 * @brief gr.phys.rad~ - acoustic radiation and directivity filter (no GUI)
 *
 * Models frequency- and angle-dependent acoustic radiation between a physical
 * resonator and spatialization (gr.amb.enc~ / gr.dac~):
 *   monopole | dipole | piston | baffle
 *
 * Inlet 0: audio signal (mono or multichannel) + messages:
 *          type <monopole|dipole|piston|baffle>, angle <0..180>, size <0.05..1>,
 *          gain <v>, clear
 * Inlet 1: float listening angle in degrees (0 = on-axis, 90 = side, 180 = rear)
 * Outlet 0: radiated audio signal
 */

#include "gr_phys.h"
#include "gr_phys_box.h"
#include "gr_phys_link.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <new>
#include <string>
#include <vector>

namespace {

constexpr int kMaxChans = 64;
constexpr const char* kObj = "gr.phys.rad~";

enum class RadType {
    Monopole = 0,
    Dipole = 1,
    Piston = 2,
    Baffle = 3
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool parseType(const std::string& s, RadType& out) {
    if (s == "monopole" || s == "omni") { out = RadType::Monopole; return true; }
    if (s == "dipole" || s == "fig8") { out = RadType::Dipole; return true; }
    if (s == "piston" || s == "tube") { out = RadType::Piston; return true; }
    if (s == "baffle" || s == "plate") { out = RadType::Baffle; return true; }
    return false;
}

struct RadChan {
    gramsci::phys::OnePole lp;
    gramsci::phys::OnePole hp;
    void reset() {
        lp.reset();
        hp.reset();
    }
};

struct RadSlot {
    RadType type = RadType::Piston;
    std::vector<RadChan> chans;
    void reset() {
        for (auto& c : chans) c.reset();
    }
};

struct PhysRad {
    t_object* owner = nullptr;
    double sr;
    RadType type;
    RadType prev_type;
    gramsci::phys::link::TwoSlotXfade xfade;
    double xfade_ms;
    double angle_deg;
    double size_m;
    double gain;
    std::array<RadSlot, 2> slots;
};

void configureRadSlot(PhysRad* x, RadSlot& sl) {
    if (x->sr <= 0.0) return;
    const double rad = std::clamp(x->angle_deg, 0.0, 180.0) * gramsci::phys::kPi / 180.0;
    const double sinOff = std::fabs(std::sin(rad * 0.5));
    const double sz = std::clamp(x->size_m, 0.05, 1.0);

    // Off-axis lowpass cutoff drops as source size and angle increase (ka ~ 1 diffraction)
    const double fc = std::clamp(343.0 / (sz * (0.2 + 2.5 * sinOff)), 250.0, 18000.0);
    const double hpHz = (sl.type == RadType::Monopole) ? 40.0 : (140.0 / sz);

    for (auto& c : sl.chans) {
        c.lp.setLowpass(fc, x->sr);
        c.hp.setLowpass(hpHz, x->sr);
    }
}

void configureRad(PhysRad* x) {
    configureRadSlot(x, x->slots[0]);
    configureRadSlot(x, x->slots[1]);
}

float dirGainFor(RadType t, double rad) {
    if (t == RadType::Dipole) return static_cast<float>(std::max(0.08, std::fabs(std::cos(rad))));
    if (t == RadType::Piston) return static_cast<float>(0.35 + 0.65 * std::max(0.0, std::cos(rad * 0.5)));
    if (t == RadType::Baffle) return static_cast<float>(0.25 + 0.75 * std::fabs(std::cos(rad * 0.5)));
    return 1.0f;
}

void rad_angle_inlet1(PhysRad* x, t_floatarg f) {
    x->angle_deg = std::clamp(static_cast<double>(f), 0.0, 180.0);
    configureRad(x);
}

bool applyMessage(PhysRad* x, const std::string& key, int argc, t_atom* argv) {
    if (key == "type" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
        RadType t;
        if (parseType(stripAt(atom_getsymbol(argv)->s_name), t) && t != x->type) {
            x->prev_type = x->type;
            x->type = t;
            const int targetSlot = (x->xfade.current == 0) ? 1 : 0;
            x->slots[targetSlot].type = t;
            x->slots[1 - targetSlot].type = x->prev_type;
            configureRadSlot(x, x->slots[targetSlot]);
            x->xfade.triggerTo(targetSlot, x->xfade_ms, x->sr);
        }
    } else if (key == "xfade" && argc >= 1) {
        x->xfade_ms = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 2000.0);
    } else if (key == "angle" && argc >= 1) {
        x->angle_deg = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 180.0);
        configureRad(x);
    } else if (key == "size" && argc >= 1) {
        x->size_m = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.05, 1.0);
        configureRad(x);
    } else if ((key == "gain" || key == "amp") && argc >= 1) {
        x->gain = std::max(0.0, static_cast<double>(atom_getfloat(argv)));
    } else if (key == "clear") {
        x->slots[0].reset();
        x->slots[1].reset();
    } else {
        return false;
    }
    return true;
}

t_int* rad_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysRad*>(w[1]);
    auto* in = reinterpret_cast<t_sample*>(w[2]);
    auto* out = reinterpret_cast<t_sample*>(w[3]);
    const int n = static_cast<int>(w[4]);
    const int nch = static_cast<int>(w[5]);

    const double rad = std::clamp(x->angle_deg, 0.0, 180.0) * gramsci::phys::kPi / 180.0;

    if (!x->xfade.active) {
        RadSlot& sl = x->slots[x->xfade.current];
        const float g = static_cast<float>(x->gain) * dirGainFor(sl.type, rad);
        for (int ch = 0; ch < nch; ++ch) {
            RadChan& rc = sl.chans[ch];
            const t_sample* inVec = in + ch * n;
            t_sample* outVec = out + ch * n;
            for (int i = 0; i < n; ++i) {
                const float s = static_cast<float>(inVec[i]);
                outVec[i] = static_cast<t_sample>(rc.lp.processLP(rc.hp.processHP(s)) * g);
            }
        }
        return w + 6;
    }

    const float gain0 = static_cast<float>(x->gain) * dirGainFor(x->slots[0].type, rad);
    const float gain1 = static_cast<float>(x->gain) * dirGainFor(x->slots[1].type, rad);
    for (int i = 0; i < n; ++i) {
        const bool run0 = x->xfade.runSlot0();
        const bool run1 = x->xfade.runSlot1();
        float g0 = 0.0f, g1 = 0.0f;
        x->xfade.nextGains(g0, g1);
        for (int ch = 0; ch < nch; ++ch) {
            const float s = static_cast<float>(in[ch * n + i]);
            float y = 0.0f;
            if (run0) {
                RadChan& rc0 = x->slots[0].chans[ch];
                y += g0 * rc0.lp.processLP(rc0.hp.processHP(s)) * gain0;
            }
            if (run1) {
                RadChan& rc1 = x->slots[1].chans[ch];
                y += g1 * rc1.lp.processLP(rc1.hp.processHP(s)) * gain1;
            }
            out[ch * n + i] = static_cast<t_sample>(y);
        }
    }
    return w + 6;
}

void rad_dsp(PhysRad* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    const int n = sp[0]->s_n;
    const int nch = std::clamp(static_cast<int>(sp[0]->s_nchans), 1, kMaxChans);
    for (auto& sl : x->slots) {
        if (static_cast<int>(sl.chans.size()) < nch) {
            sl.chans.resize(static_cast<size_t>(nch));
        }
    }
    signal_setmultiout(&sp[1], nch);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        x->slots[0].reset();
        x->slots[1].reset();
    }
    configureRad(x);
    dsp_add(rad_perform, 5, x, sp[0]->s_vec, sp[1]->s_vec, n, nch);
}

}  // namespace

class GrPhysRad : public gramsci::phys::Box<GrPhysRad> {
public:
    static constexpr const char* kName = "gr.phys.rad~";
    static constexpr const char* kSummarySample = "  monopole  angle 000";

    PhysRad s;

    static const char* typeName(RadType t) {
        switch (t) {
            case RadType::Monopole: return "monopole";
            case RadType::Dipole: return "dipole";
            case RadType::Piston: return "piston";
            default: return "baffle";
        }
    }

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.slots[0].chans.assign(1, RadChan());
        s.slots[1].chans.assign(1, RadChan());
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.type = RadType::Piston;
        s.prev_type = RadType::Piston;
        s.xfade = gramsci::phys::link::TwoSlotXfade{};
        s.xfade_ms = 20.0;
        s.angle_deg = 20.0;
        s.size_m = 0.2;
        s.gain = 1.0;
        parseCreation(
            [&](int, const t_atom& a) {
                if (a.a_type != A_SYMBOL) return;
                RadType t;
                if (parseType(stripAt(a.a_w.w_symbol->s_name), t)) s.type = t;
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        s.prev_type = s.type;
        s.slots[0].type = s.type;
        s.slots[1].type = s.type;
        s.xfade = gramsci::phys::link::TwoSlotXfade{};
        configureRad(&s);
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { rad_dsp(&s, sp); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("angle", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        bool ok;
        if (key == "type" && argc >= 1 && argv[0].a_type == A_FLOAT) {      // the panel sends the index
            t_atom a;
            SETSYMBOL(&a, gensym(typeName(static_cast<RadType>(std::clamp(static_cast<int>(atom_getfloat(argv)), 0, 3)))));
            ok = applyMessage(&s, key, 1, &a);
        } else {
            ok = applyMessage(&s, key, argc, argv);
        }
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Radiation");
        b.addCombo("Radiator type", "type", static_cast<int>(s.type), {"monopole", "dipole", "piston", "baffle"});
        b.addFloat("Listening angle (degrees, 0 = on-axis)", "angle", static_cast<float>(s.angle_deg), 0.0f, 180.0f);
        b.addFloat("Source size (m)", "size", static_cast<float>(s.size_m), 0.05f, 1.0f);
        b.addFloat("Gain", "gain", static_cast<float>(s.gain), 0.0f, 4.0f);
        b.addFloat("Type crossfade (ms)", "xfade", static_cast<float>(s.xfade_ms), 0.0f, 2000.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  %s  angle %.0f", typeName(s.type), s.angle_deg); }
};

extern "C" void setup_gr0x2ephys0x2erad_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysRad::registerClass("gr.phys.rad~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2ephys0x2erad0x7e(void) { setup_gr0x2ephys0x2erad_tilde(); }
