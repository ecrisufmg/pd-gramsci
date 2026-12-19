/**
 * @file phys_couple_tilde.cpp
 * @brief gr.phys.couple~ - acoustic/mechanical impedance coupling stage (no GUI)
 *
 * Models impedance mismatch (Z2/Z1), frequency-dependent transmission/reflection
 * filtering, and loss across a bridge, mount, or junction. Supports multichannel signals.
 *
 * Inlet 0: incoming wave/vibration signal (mono or N-channel) + messages:
 *          z_ratio <v>, loss <0..1>, cutoff <Hz>, tilt <-1..1>, clear
 * Inlet 1: float impedance ratio Z2/Z1 (> 0)
 * Outlet 0: transmitted signal (to next resonator / body)
 * Outlet 1: reflected signal (frequency-weighted reflection)
 */

#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <new>
#include <string>
#include <vector>

namespace {

constexpr int kMaxChans = 64;
constexpr const char* kObj = "gr.phys.cpl.bridge~";

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

struct ChanFilter {
    gramsci::phys::OnePole lp;
    gramsci::phys::OnePole quadDC;
    void reset(double cutoffHz, double sr) {
        lp.reset();
        lp.setLowpass(cutoffHz, sr);
        quadDC.reset();
        quadDC.setLowpass(15.0, sr);
    }
};

struct PhysCouple {
    t_object* owner = nullptr;
    t_float z_ratio;
    t_float loss;
    t_float cutoff;
    t_float tilt;
    t_float sat;
    t_float quad;
    double sr;
    int n_chans;
    std::vector<ChanFilter> chans;
};

void updateFilters(PhysCouple* x) {
    if (x->sr <= 0.0) return;
    for (auto& c : x->chans) {
        c.lp.setLowpass(static_cast<double>(x->cutoff), x->sr);
    }
}

void couple_z_inlet1(PhysCouple* x, t_floatarg f) {
    x->z_ratio = std::clamp(static_cast<float>(f), 0.001f, 1000.0f);
}

bool applyMessage(PhysCouple* x, const std::string& key, int argc, t_atom* argv) {
    if ((key == "z_ratio" || key == "z") && argc >= 1) {
        x->z_ratio = std::clamp(atom_getfloat(argv), 0.001f, 1000.0f);
    } else if (key == "loss" && argc >= 1) {
        x->loss = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "cutoff" && argc >= 1) {
        x->cutoff = std::clamp(atom_getfloat(argv), 20.0f, 20000.0f);
        updateFilters(x);
    } else if (key == "tilt" && argc >= 1) {
        x->tilt = std::clamp(atom_getfloat(argv), -1.0f, 1.0f);
    } else if ((key == "sat" || key == "saturation" || key == "drive") && argc >= 1) {
        x->sat = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if ((key == "quad" || key == "quadratic") && argc >= 1) {
        x->quad = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "clear") {
        for (auto& c : x->chans) {
            c.lp.reset();
            c.quadDC.reset();
        }
    } else {
        return false;
    }
    return true;
}

t_int* couple_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysCouple*>(w[1]);
    auto* in = reinterpret_cast<t_sample*>(w[2]);
    auto* outT = reinterpret_cast<t_sample*>(w[3]);
    auto* outR = reinterpret_cast<t_sample*>(w[4]);
    const int n = static_cast<int>(w[5]);
    const int nch = static_cast<int>(w[6]);

    // R = (1 - Z2/Z1) / (1 + Z2/Z1), energy-scaled transmission T = sqrt(1 - R^2) * (1 - loss)
    const float zr = std::max(0.001f, static_cast<float>(x->z_ratio));
    const float refl = (1.0f - zr) / (1.0f + zr);
    const float transGain = std::sqrt(std::max(0.0f, 1.0f - refl * refl)) * (1.0f - static_cast<float>(x->loss));
    const float reflGain = refl * (1.0f - static_cast<float>(x->loss));
    const float tlt = static_cast<float>(x->tilt);
    const float satAmt = std::clamp(static_cast<float>(x->sat), 0.0f, 1.0f);
    const float satK = 1.0f + 2.5f * satAmt;
    const float quadAmt = std::clamp(static_cast<float>(x->quad), 0.0f, 1.0f) * 0.45f;

    for (int ch = 0; ch < nch; ++ch) {
        ChanFilter& cf = x->chans[ch];
        const t_sample* inVec = in + ch * n;
        t_sample* tVec = outT + ch * n;
        t_sample* rVec = outR + ch * n;

        for (int i = 0; i < n; ++i) {
            const float s = static_cast<float>(inVec[i]);
            const float lp = cf.lp.processLP(s);
            const float hp = s - lp;

            // tilt < 0 emphasizes lowpass transmission (soft mount), tilt > 0 emphasizes highpass (bright bridge)
            const float shaped = (tlt < 0.0f)
                                     ? (s + (-tlt) * (lp - s))
                                     : (s + tlt * (hp - s));
            float trans = shaped * transGain;
            float reflOut = (s - shaped * 0.5f) * reflGain;
            if (quadAmt > 1e-5f) {
                trans += cf.quadDC.processHP(quadAmt * trans * trans);
            }
            if (satAmt > 1e-5f) {
                trans = std::tanh(trans * satK) / satK;
                reflOut = std::tanh(reflOut * satK) / satK;
            }

            tVec[i] = static_cast<t_sample>(trans);
            rVec[i] = static_cast<t_sample>(reflOut);
        }
    }

    return w + 7;
}

void couple_dsp(PhysCouple* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    const int n = sp[0]->s_n;
    const int nch = std::clamp(static_cast<int>(sp[0]->s_nchans), 1, kMaxChans);

    x->n_chans = nch;
    if (static_cast<int>(x->chans.size()) < nch) {
        x->chans.resize(static_cast<size_t>(nch));
    }

    signal_setmultiout(&sp[1], nch);
    signal_setmultiout(&sp[2], nch);

    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        for (auto& c : x->chans) c.reset(static_cast<double>(x->cutoff), sr);
    } else {
        updateFilters(x);
    }

    dsp_add(couple_perform, 6, x, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, n, nch);
}

}  // namespace

class GrPhysCouple : public gramsci::phys::Box<GrPhysCouple> {
public:
    static constexpr const char* kName = "gr.phys.cpl.bridge~";
    static constexpr const char* kSummarySample = "  Z2/Z1 000.000  loss 0.00";

    PhysCouple s;

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.chans.assign(1, ChanFilter());
        s.z_ratio = 2.0f;
        s.loss = 0.05f;
        s.cutoff = 3500.0f;
        s.tilt = -0.35f;
        s.sat = 0.15f;
        s.quad = 0.0f;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.n_chans = 1;
        s.chans[0].reset(static_cast<double>(s.cutoff), s.sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) s.z_ratio = std::clamp(v, 0.001f, 1000.0f);
                else if (k == 1) s.loss = std::clamp(v, 0.0f, 1.0f);
                else if (k == 2) s.cutoff = std::clamp(v, 20.0f, 20000.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        updateFilters(&s);
        boxSetup(p);
        portsInit(2);
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { couple_dsp(&s, sp); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("z_ratio", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool ok = applyMessage(&s, key, argc, argv);
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Coupling");
        b.addFloat("Impedance ratio Z2/Z1", "z_ratio", s.z_ratio, 0.001f, 1000.0f);
        b.addFloat("Loss", "loss", s.loss, 0.0f, 1.0f);
        b.addFloat("Cutoff (Hz)", "cutoff", s.cutoff, 20.0f, 20000.0f);
        b.addFloat("Tilt (-1 soft mount, 1 bright bridge)", "tilt", s.tilt, -1.0f, 1.0f);
        b.addFloat("Bridge saturation", "sat", s.sat, 0.0f, 1.0f);
        b.addFloat("Quadratic nonlinearity", "quad", s.quad, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  Z2/Z1 %.3g  loss %.2f", static_cast<double>(s.z_ratio), static_cast<double>(s.loss)); }
};

namespace {
void registerCouple() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysCouple::registerClass("gr.phys.cpl.bridge~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    GrPhysCouple::registerAlias("gr.phys.couple~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2ecpl0x2ebridge_tilde(void) { registerCouple(); }
extern "C" void setup_gr0x2ephys0x2ecpl0x2ebridge0x7e(void) { registerCouple(); }
extern "C" void setup_gr0x2ephys0x2ecouple_tilde(void) { registerCouple(); }
extern "C" void setup_gr0x2ephys0x2ecouple0x7e(void) { registerCouple(); }
