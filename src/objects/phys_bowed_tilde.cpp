/**
 * @file phys_bowed_tilde.cpp
 * @brief gr.phys.bowed~ - coupled bidirectional bowed-string waveguide (no GUI)
 *
 * Implements a closed-form sample-accurate bow-string nonlinear friction junction
 * between bridge and nut delay lines (McIntyre-Woodhouse / Smith-Demoucron),
 * naturally exhibiting Helmholtz motion, S-motion, subharmonics, and overpressure.
 *
 * With length <m> (and diameter <mm>, tension <N>, material <name>) the frequency and the
 * stiffness follow from the dimensions of a real string.
 *
 * Inlet 0: bow velocity (signal or float in [-2, 2]) + messages:
 *          freq <Hz>, note <midi>, bow <vel> [pressure], vel <v>, pressure <0..2.5>,
 *          pos <0.03..0.5>, blend <0..1>, mode rosin|creak, stiff <0..1>,
 *          decay <sec>, hf_damp <0..1.5>, slope <v>, gain <v>, stop, clear
 * Inlet 1: pressure modulation signal (added to @pressure; 0 when unconnected)
 * Inlet 2: external audio excitation signal (e.g. from mallet~ or pluck~; 0 when unconnected)
 * Inlet 3: float frequency in Hz
 * Outlet 0: bowed string audio output
 * Outlet 1: bridge output (for gr.phys.couple~ -> gr.phys.fdnbody~)
 */

#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <new>
#include <string>

namespace {

constexpr const char* kObj = "gr.phys.bowed~";

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

double midiToHz(double note) {
    return 440.0 * std::pow(2.0, (note - 69.0) / 12.0);
}

struct PhysBowed {
    t_object* owner = nullptr;
    t_float vel;
    t_float pressure;
    t_float blend;
    t_float slope;
    t_float gain;
    double sr;
    double freq;
    double pos;
    double decay;
    double hf_damp;
    double stiff;
    gramsci::phys::StringDimensions dim;

    gramsci::phys::BowedString str;
};

void configureBowed(PhysBowed* x) {
    if (x->sr <= 0.0) return;
    x->str.configure(x->freq, x->pos, x->decay, x->hf_damp, x->stiff);
}

void bowed_float(PhysBowed* x, t_floatarg f) {
    x->vel = std::clamp(static_cast<float>(f), -2.0f, 2.0f);
}

void bowed_freq_inlet3(PhysBowed* x, t_floatarg f) {
    if (f > 15.0f) {
        x->dim.length = 0.0;
        x->freq = static_cast<double>(f);
        configureBowed(x);
    }
}

bool applyMessage(PhysBowed* x, const std::string& key, int argc, t_atom* argv) {
    if (x->dim.set(x->owner, kObj, key, argc, argv)) {
        x->dim.apply(x->freq, x->stiff, x->sr);
        configureBowed(x);
        return true;
    }
    if ((key == "freq" || key == "note") && argc >= 1) x->dim.length = 0.0;
    if (key == "bow") {
        if (argc >= 1) x->vel = std::clamp(atom_getfloat(argv), -2.0f, 2.0f);
        if (argc >= 2) x->pressure = std::clamp(atom_getfloat(argv + 1), 0.0f, 40.0f);
    } else if (key == "freq" && argc >= 1) {
        x->freq = std::max(20.0, static_cast<double>(atom_getfloat(argv)));
        configureBowed(x);
    } else if (key == "note" && argc >= 1) {
        x->freq = midiToHz(static_cast<double>(atom_getfloat(argv)));
        configureBowed(x);
    } else if (key == "vel" && argc >= 1) {
        x->vel = std::clamp(atom_getfloat(argv), -2.0f, 2.0f);
    } else if ((key == "pressure" || key == "force") && argc >= 1) {
        x->pressure = std::clamp(atom_getfloat(argv), 0.0f, 40.0f);
    } else if (key == "pos" && argc >= 1) {
        x->pos = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.03, 0.5);
        configureBowed(x);
    } else if (key == "blend" && argc >= 1) {
        x->blend = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "mode" && argc >= 1) {
        const std::string m = stripAt(atom_getsymbol(argv)->s_name);
        if (m == "rosin") x->blend = 0.0f;
        else if (m == "creak") x->blend = 1.0f;
    } else if (key == "stiff" && argc >= 1) {
        x->stiff = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
        configureBowed(x);
    } else if (key == "decay" && argc >= 1) {
        x->decay = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.05, 30.0);
        configureBowed(x);
    } else if (key == "hf_damp" && argc >= 1) {
        x->hf_damp = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.5);
        configureBowed(x);
    } else if ((key == "slope" || key == "rosin") && argc >= 1) {
        x->slope = std::clamp(atom_getfloat(argv), 0.5f, 20.0f);
    } else if (key == "gain" && argc >= 1) {
        x->gain = std::max(0.0f, atom_getfloat(argv));
    } else if (key == "stop") {
        x->vel = 0.0f;
    } else if (key == "clear" || key == "panic") {
        x->str.reset();
    } else {
        return false;
    }
    return true;
}

t_int* bowed_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysBowed*>(w[1]);
    auto* inVel = reinterpret_cast<t_sample*>(w[2]);
    auto* inPressMod = reinterpret_cast<t_sample*>(w[3]);
    auto* inExt = reinterpret_cast<t_sample*>(w[4]);
    auto* outSig = reinterpret_cast<t_sample*>(w[5]);
    auto* outBr = reinterpret_cast<t_sample*>(w[6]);
    const int n = static_cast<int>(w[7]);

    const float baseP = static_cast<float>(x->pressure);
    const float slope = static_cast<float>(x->slope);
    const float bl = static_cast<float>(x->blend);
    const float g = static_cast<float>(x->gain);

    for (int i = 0; i < n; ++i) {
        const float vBow = static_cast<float>(inVel[i]);
        const float pBow = std::clamp(baseP + static_cast<float>(inPressMod[i]), 0.0f, 40.0f);
        const float ext = static_cast<float>(inExt[i]);
        float br = 0.0f;
        x->str.processSample(vBow, pBow, slope, bl, ext, br);
        const float y = gramsci::phys::softLimit(br * g, 0.92f);
        outSig[i] = static_cast<t_sample>(y);
        outBr[i] = static_cast<t_sample>(y);
    }

    return w + 8;
}

void bowed_dsp(PhysBowed* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        x->str.init(sr);
        configureBowed(x);
    }
    dsp_add(bowed_perform, 7, x, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[3]->s_vec, sp[4]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysBowed : public gramsci::phys::Box<GrPhysBowed> {
public:
    static constexpr const char* kName = "gr.phys.bowed~";
    static constexpr const char* kSummarySample = "  000.0 Hz  pos 0.00  pressure 00.00";

    PhysBowed s;

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.vel = 0.0f;
        s.pressure = 0.25f;
        s.blend = 0.0f;
        s.slope = 6.0f;
        s.gain = 0.65f;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.freq = 196.0;
        s.pos = 0.12;
        s.decay = 4.0;
        s.hf_damp = 0.4;
        s.stiff = 0.05;
        s.str.init(s.sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                const float v = atom_getfloat(const_cast<t_atom*>(&a));
                if (k == 0 && v > 15.0f) s.freq = static_cast<double>(v);
                else if (k == 1) s.pos = std::clamp(static_cast<double>(v), 0.03, 0.5);
                else if (k == 2) s.pressure = std::clamp(v, 0.0f, 40.0f);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        configureBowed(&s);
        setSignalScalar(s.vel);
        boxSetup(p);
        portsInit(2);
        addSignalInlet();
        addSignalInlet();
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { bowed_dsp(&s, sp); }

    void onFloat(int, float f) {
        bowed_float(&s, f);
        setSignalScalar(s.vel);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 3 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            bowed_freq_inlet3(&s, atom_getfloat(argv));
            repaint(gramsci::LAYER_MAIN);
        }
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
        b.section("String");
        b.addFloat("Frequency (Hz)", "freq", static_cast<float>(s.freq), 20.0f, 2000.0f);
        b.addFloat("MIDI note", "note", static_cast<float>(69.0 + 12.0 * std::log2(std::max(20.0, s.freq) / 440.0)), 12.0f, 108.0f);
        b.addFloat("Decay (s)", "decay", static_cast<float>(s.decay), 0.05f, 30.0f);
        b.addFloat("High-frequency damping", "hf_damp", static_cast<float>(s.hf_damp), 0.0f, 1.5f);
        b.addFloat("Stiffness", "stiff", static_cast<float>(s.stiff), 0.0f, 1.0f);
        b.addFloat("Output gain", "gain", s.gain, 0.0f, 4.0f);
        s.dim.properties(b);
        b.section("Bow");
        b.addFloat("Bow position along the string", "pos", static_cast<float>(s.pos), 0.03f, 0.5f);
        b.addFloat("Pressure", "pressure", s.pressure, 0.0f, 40.0f);
        b.addFloat("Rosin slope", "slope", s.slope, 0.5f, 20.0f);
        b.addFloat("Blend (0 rosin, 1 creak)", "blend", s.blend, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %.1f Hz  pos %.2f  pressure %.2f", s.freq, s.pos, static_cast<double>(s.pressure));
    }
};

extern "C" void setup_gr0x2ephys0x2ebowed_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysBowed::registerClass("gr.phys.bowed~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2ebowed0x7e(void) { setup_gr0x2ephys0x2ebowed_tilde(); }
