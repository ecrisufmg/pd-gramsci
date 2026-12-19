/**
 * @file phys_mallet_tilde.cpp
 * @brief gr.phys.mallet~ - physical mallet / impact exciter (no GUI)
 *
 * Continuously interpolates hardness in [0, 2]:
 *   0.0 = felt (soft), 1.0 = wood (medium), 2.0 = metal (hard).
 *
 * Inlet 0: audio passthrough + messages (bang, float velocity, strike <amp> [hardness],
 *          hardness <0..2>, mallet <0..2>, amp <v>, noise <0..2>, vel_hard <v>)
 * Inlet 1: float hardness (0..2)
 * Outlet 0: excitation force signal
 */

#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <new>
#include <string>

namespace {

constexpr int kMaxVoices = 8;
constexpr const char* kObj = "gr.phys.exc.mallet~";

struct PhysMallet {
    t_object* owner = nullptr;
    t_float hardness;
    t_float amp;
    t_float noise;
    t_float vel_hard;
    t_float contact;
    double sr;
    int next_voice;
    std::array<gramsci::phys::MalletVoice, kMaxVoices> voices;
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

void triggerVoice(PhysMallet* x, float vel, float hard) {
    const float v = std::max(0.0f, vel);
    if (v <= 0.0f) return;
    // Optional velocity-to-hardness coupling: harder hits brighten the mallet
    const float h = std::clamp(hard + (v - 0.5f) * static_cast<float>(x->vel_hard), 0.0f, 2.0f);

    // Prefer an inactive voice; otherwise steal round-robin
    int idx = -1;
    for (int i = 0; i < kMaxVoices; ++i) {
        if (!x->voices[i].active) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        idx = x->next_voice;
        x->next_voice = (x->next_voice + 1) % kMaxVoices;
    }
    x->voices[idx].trigger(v, h, static_cast<float>(x->noise), x->sr, static_cast<float>(x->contact));
}

void mallet_bang(PhysMallet* x) {
    triggerVoice(x, static_cast<float>(x->amp), static_cast<float>(x->hardness));
}

void mallet_float(PhysMallet* x, t_floatarg f) {
    if (f > 0.0f) {
        triggerVoice(x, static_cast<float>(f) * static_cast<float>(x->amp), static_cast<float>(x->hardness));
    }
}

bool applyMessage(PhysMallet* x, const std::string& key, int argc, t_atom* argv) {
    if (key == "strike") {
        const float v = (argc >= 1 && argv[0].a_type == A_FLOAT)
                            ? atom_getfloat(argv) * static_cast<float>(x->amp)
                            : static_cast<float>(x->amp);
        const float h = (argc >= 2 && argv[1].a_type == A_FLOAT)
                            ? atom_getfloat(argv + 1)
                            : static_cast<float>(x->hardness);
        triggerVoice(x, v, h);
    } else if ((key == "hardness" || key == "mallet") && argc >= 1) {
        x->hardness = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if (key == "amp" && argc >= 1) {
        x->amp = std::max(0.0f, atom_getfloat(argv));
    } else if (key == "noise" && argc >= 1) {
        x->noise = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if (key == "vel_hard" && argc >= 1) {
        x->vel_hard = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if ((key == "contact" || key == "dur") && argc >= 1) {
        const float c = atom_getfloat(argv);
        x->contact = (c > 0.0f) ? std::clamp(c, 0.15f, 60.0f) : 0.0f;
    } else if (key == "clear") {
        for (auto& v : x->voices) v.active = false;
    } else {
        return false;
    }
    return true;
}

t_int* mallet_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysMallet*>(w[1]);
    auto* in = reinterpret_cast<t_sample*>(w[2]);
    auto* out = reinterpret_cast<t_sample*>(w[3]);
    int n = static_cast<int>(w[4]);

    for (int i = 0; i < n; ++i) {
        float sum = static_cast<float>(in[i]);
        for (auto& v : x->voices) {
            if (v.active) sum += v.nextSample();
        }
        out[i] = static_cast<t_sample>(sum);
    }
    return w + 5;
}

void mallet_dsp(PhysMallet* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        for (auto& v : x->voices) {
            if (v.active) v.init(sr, v.whiteRng.state);
        }
    }
    dsp_add(mallet_perform, 4, x, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysMallet : public gramsci::phys::Box<GrPhysMallet> {
public:
    static constexpr const char* kName = "gr.phys.exc.mallet~";
    static constexpr const char* kSummarySample = "  hardness 0.00  amp 0.00";

    PhysMallet s;

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.hardness = 1.5f;
        s.amp = 1.0f;
        s.noise = 1.0f;
        s.vel_hard = 0.0f;
        s.contact = 0.0f;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.next_voice = 0;
        for (int i = 0; i < kMaxVoices; ++i) {
            s.voices[i].init(s.sr, 0x13579BDFu + static_cast<uint32_t>(i * 977));
            s.voices[i].active = false;
        }
        parseCreation(
            [&](int k, const t_atom& a) {
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) s.hardness = std::clamp(v, 0.0f, 2.0f);
                else if (k == 1) s.amp = std::max(0.0f, v);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { mallet_dsp(&s, sp); }
    void onBang(int) { mallet_bang(&s); }
    void onFloat(int, float f) { mallet_float(&s, f); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("hardness", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool ok = applyMessage(&s, key, argc, argv);
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Mallet");
        b.addFloat("Hardness (0 felt, 1 wood, 2 metal)", "hardness", s.hardness, 0.0f, 2.0f);
        b.addFloat("Amplitude", "amp", s.amp, 0.0f, 4.0f);
        b.addFloat("Noise", "noise", s.noise, 0.0f, 2.0f);
        b.addFloat("Velocity to hardness", "vel_hard", s.vel_hard, 0.0f, 2.0f);
        b.addFloat("Contact time (ms, 0 auto)", "contact", s.contact, 0.0f, 60.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  hardness %.2f  amp %.2f", static_cast<double>(s.hardness), static_cast<double>(s.amp)); }
};

namespace {
void registerMallet() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysMallet::registerClass("gr.phys.exc.mallet~", true, CLASS_DEFAULT);
    GrPhysMallet::registerAlias("gr.phys.mallet~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2eexc0x2emallet_tilde(void) { registerMallet(); }
extern "C" void setup_gr0x2ephys0x2eexc0x2emallet0x7e(void) { registerMallet(); }
extern "C" void setup_gr0x2ephys0x2emallet_tilde(void) { registerMallet(); }
extern "C" void setup_gr0x2ephys0x2emallet0x7e(void) { registerMallet(); }
