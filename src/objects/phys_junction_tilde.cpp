/**
 * @file phys_junction_tilde.cpp
 * @brief gr.phys.junction~ - 2-port Kelly-Lochbaum scattering junction (no GUI)
 *
 * Computes wave scattering between two media with impedance ratio Z2/Z1:
 *   k = (1 - Z2/Z1) / (1 + Z2/Z1)
 *   p+_right = (p+_left + k * (p+_left - p-_right)) * (1 - loss)
 *   p-_left  = (p-_right + k * (p+_left - p-_right)) * (1 - loss)
 *
 * Inlet 0: p+_left signal + messages (z_ratio <v>, area_ratio <v>, loss <0..1>)
 * Inlet 1: p-_right signal
 * Inlet 2: float impedance ratio Z2/Z1
 * Outlet 0: p+_right (scattered/transmitted rightward)
 * Outlet 1: p-_left (scattered/reflected leftward)
 */

#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace {

constexpr const char* kObj = "gr.phys.cpl.junction~";

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

struct PhysJunction {
    t_object* owner = nullptr;
    t_float z_ratio;
    t_float loss;
    gramsci::phys::ScatteringJunction2 junc;
};

void junc_z_inlet2(PhysJunction* x, t_floatarg f) {
    x->z_ratio = std::clamp(static_cast<float>(f), 0.001f, 1000.0f);
    x->junc.setImpedanceRatio(x->z_ratio);
}

bool applyMessage(PhysJunction* x, const std::string& key, int argc, t_atom* argv) {
    if ((key == "z_ratio" || key == "z") && argc >= 1) {
        x->z_ratio = std::clamp(atom_getfloat(argv), 0.001f, 1000.0f);
        x->junc.setImpedanceRatio(x->z_ratio);
    } else if (key == "area_ratio" && argc >= 1) {
        const float ar = std::clamp(atom_getfloat(argv), 0.001f, 1000.0f);
        x->z_ratio = 1.0f / ar;
        x->junc.setImpedanceRatio(x->z_ratio);
    } else if (key == "loss" && argc >= 1) {
        x->loss = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else {
        return false;
    }
    return true;
}

t_int* junction_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysJunction*>(w[1]);
    auto* inL = reinterpret_cast<t_sample*>(w[2]);
    auto* inR = reinterpret_cast<t_sample*>(w[3]);
    auto* outR = reinterpret_cast<t_sample*>(w[4]);
    auto* outL = reinterpret_cast<t_sample*>(w[5]);
    const int n = static_cast<int>(w[6]);

    const float g = 1.0f - static_cast<float>(x->loss);
    for (int i = 0; i < n; ++i) {
        float pR = 0.0f, pL = 0.0f;
        x->junc.process(static_cast<float>(inL[i]), static_cast<float>(inR[i]), pR, pL);
        outR[i] = static_cast<t_sample>(pR * g);
        outL[i] = static_cast<t_sample>(pL * g);
    }
    return w + 7;
}

void junction_dsp(PhysJunction* x, t_signal** sp) {
    dsp_add(junction_perform, 6, x, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[3]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysJunction : public gramsci::phys::Box<GrPhysJunction> {
public:
    static constexpr const char* kName = "gr.phys.cpl.junction~";
    static constexpr const char* kSummarySample = "  Z2/Z1 000.000  loss 0.00";

    PhysJunction s;

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.z_ratio = 2.0f;
        s.loss = 0.0f;
        parseCreation(
            [&](int k, const t_atom& a) {
                if (k == 0) s.z_ratio = std::clamp(atom_getfloat(const_cast<t_atom*>(&a)), 0.001f, 1000.0f);
                else if (k == 1) s.loss = std::clamp(atom_getfloat(const_cast<t_atom*>(&a)), 0.0f, 1.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        s.junc.setImpedanceRatio(s.z_ratio);
        boxSetup(p);
        portsInit(2);
        addSignalInlet();
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { junction_dsp(&s, sp); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 2 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            junc_z_inlet2(&s, atom_getfloat(argv));
            repaint(gramsci::LAYER_MAIN);
        }
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool ok = applyMessage(&s, key, argc, argv);
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Junction");
        b.addFloat("Impedance ratio Z2/Z1", "z_ratio", s.z_ratio, 0.001f, 1000.0f);
        b.addFloat("Loss", "loss", s.loss, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  Z2/Z1 %.3g  loss %.2f", static_cast<double>(s.z_ratio), static_cast<double>(s.loss)); }
};

namespace {
void registerJunction() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysJunction::registerClass("gr.phys.cpl.junction~", true, CLASS_DEFAULT);
    GrPhysJunction::registerAlias("gr.phys.junction~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2ecpl0x2ejunction_tilde(void) { registerJunction(); }
extern "C" void setup_gr0x2ephys0x2ecpl0x2ejunction0x7e(void) { registerJunction(); }
extern "C" void setup_gr0x2ephys0x2ejunction_tilde(void) { registerJunction(); }
extern "C" void setup_gr0x2ephys0x2ejunction0x7e(void) { registerJunction(); }
