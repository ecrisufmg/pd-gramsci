/**
 * @file phys_bow_tilde.cpp
 * @brief gr.phys.bow~ - continuous stick-slip friction exciter (no GUI)
 *
 * Inlet 0: bow velocity (signal or float in [-2, 2]) + messages:
 *          bow <vel> [pressure], vel <v>, pressure <0..2>, force <0..2>,
 *          slope <0.5..20>, rosin <v>, noise <0..2>, smooth <ms>, stop
 * Inlet 1: pressure modulation signal (added to @pressure; 0 when unconnected)
 * Inlet 2: float base pressure (0..2)
 * Outlet 0: bow friction force signal (AC-coupled)
 */

#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <new>
#include <string>

namespace {

constexpr const char* kObj = "gr.phys.med.bow~";

struct PhysBow {
    t_object* owner = nullptr;
    t_float vel;
    t_float pressure;
    t_float slope;
    t_float noise;
    t_float smooth_ms;
    t_float blend;
    double sr;
    gramsci::phys::BowExciter bow;
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

void bow_float(PhysBow* x, t_floatarg f) {
    x->vel = std::clamp(static_cast<float>(f), -2.0f, 2.0f);
}

bool applyMessage(PhysBow* x, const std::string& key, int argc, t_atom* argv) {
    if (key == "bow") {
        if (argc >= 1) x->vel = std::clamp(atom_getfloat(argv), -2.0f, 2.0f);
        if (argc >= 2) x->pressure = std::clamp(atom_getfloat(argv + 1), 0.0f, 2.0f);
    } else if (key == "vel" && argc >= 1) {
        x->vel = std::clamp(atom_getfloat(argv), -2.0f, 2.0f);
    } else if ((key == "pressure" || key == "force") && argc >= 1) {
        x->pressure = std::clamp(atom_getfloat(argv), 0.0f, 3.0f);
    } else if ((key == "slope" || key == "rosin") && argc >= 1) {
        x->slope = std::clamp(atom_getfloat(argv), 0.5f, 20.0f);
    } else if (key == "noise" && argc >= 1) {
        x->noise = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if (key == "smooth" && argc >= 1) {
        x->smooth_ms = std::clamp(atom_getfloat(argv), 1.0f, 250.0f);
        x->bow.setSmoothMs(static_cast<double>(x->smooth_ms));
    } else if (key == "blend" && argc >= 1) {
        x->blend = std::clamp(atom_getfloat(argv), -1.0f, 1.0f);
    } else if (key == "mode" && argc >= 1) {
        const std::string m = stripAt(atom_getsymbol(argv)->s_name);
        if (m == "rosin") x->blend = 0.0f;
        else if (m == "creak") x->blend = 1.0f;
        else if (m == "auto") x->blend = -1.0f;
    } else if (key == "stop") {
        x->vel = 0.0f;
    } else {
        return false;
    }
    return true;
}

t_int* bow_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysBow*>(w[1]);
    auto* inVel = reinterpret_cast<t_sample*>(w[2]);
    auto* inPressMod = reinterpret_cast<t_sample*>(w[3]);
    auto* out = reinterpret_cast<t_sample*>(w[4]);
    const int n = static_cast<int>(w[5]);

    const float baseP = static_cast<float>(x->pressure);
    const float s = static_cast<float>(x->slope);
    const float nse = static_cast<float>(x->noise);
    const float bl = static_cast<float>(x->blend);

    for (int i = 0; i < n; ++i) {
        const float vBow = static_cast<float>(inVel[i]);
        const float pBow = std::clamp(baseP + static_cast<float>(inPressMod[i]), 0.0f, 3.0f);
        out[i] = static_cast<t_sample>(x->bow.process(vBow, pBow, 0.0f, s, nse, bl));
    }
    return w + 6;
}

void bow_dsp(PhysBow* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        x->bow.init(sr, static_cast<double>(x->smooth_ms));
    }
    dsp_add(bow_perform, 5, x, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysBow : public gramsci::phys::Box<GrPhysBow> {
public:
    static constexpr const char* kName = "gr.phys.med.bow~";
    static constexpr const char* kSummarySample = "  pressure 0.00  slope 00.0";

    PhysBow s;

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.vel = 0.0f;
        s.pressure = 0.5f;
        s.slope = 5.0f;
        s.noise = 1.0f;
        s.smooth_ms = 25.0f;
        s.blend = -1.0f;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.bow.init(s.sr, static_cast<double>(s.smooth_ms));
        parseCreation(
            [&](int k, const t_atom& a) {
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0) s.vel = std::clamp(v, -2.0f, 2.0f);
                else if (k == 1) s.pressure = std::clamp(v, 0.0f, 2.0f);
                else if (k == 2) s.slope = std::clamp(v, 0.5f, 20.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        setSignalScalar(s.vel);
        boxSetup(p);
        portsInit(1);
        addSignalInlet();
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { bow_dsp(&s, sp); }

    void onFloat(int, float f) {
        bow_float(&s, f);
        setSignalScalar(s.vel);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 2 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("pressure", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool ok = applyMessage(&s, key, argc, argv);
        if (ok) {
            setSignalScalar(s.vel);
            repaint(gramsci::LAYER_MAIN);
        }
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Bow");
        b.addFloat("Pressure", "pressure", s.pressure, 0.0f, 3.0f);
        b.addFloat("Rosin slope", "slope", s.slope, 0.5f, 20.0f);
        b.addFloat("Noise", "noise", s.noise, 0.0f, 2.0f);
        b.addFloat("Velocity smoothing (ms)", "smooth", s.smooth_ms, 1.0f, 250.0f);
        b.addFloat("Blend (-1 auto, 0 rosin, 1 creak)", "blend", s.blend, -1.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  pressure %.2f  slope %.1f", static_cast<double>(s.pressure), static_cast<double>(s.slope)); }
};

namespace {
void registerBow() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysBow::registerClass("gr.phys.med.bow~", true, CLASS_DEFAULT);
    GrPhysBow::registerAlias("gr.phys.bow~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2emed0x2ebow_tilde(void) { registerBow(); }
extern "C" void setup_gr0x2ephys0x2emed0x2ebow0x7e(void) { registerBow(); }
extern "C" void setup_gr0x2ephys0x2ebow_tilde(void) { registerBow(); }
extern "C" void setup_gr0x2ephys0x2ebow0x7e(void) { registerBow(); }
