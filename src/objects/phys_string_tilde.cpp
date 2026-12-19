/**
 * @file phys_string_tilde.cpp
 * @brief gr.phys.string~ - dispersive 1D waveguide string with optional coupled bow (no GUI)
 *
 * Default (@bow 0): open-loop 1D waveguide excited by any signal on inlet 0
 *   (e.g. gr.phys.exc~ in mallet, pluck, bow, blow, or reed mode).
 * Coupled bow option (@bow 1, or when bow_vel signal / bow message is used):
 *   sample-accurate McIntyre-Woodhouse / Smith-Demoucron closed-loop friction
 *   junction at bow position @pos, naturally producing Helmholtz motion,
 *   S-motion, subharmonics, and Lachenmann overpressure without [block~ 1].
 *
 * With length <m> (and diameter <mm>, tension <N>, material <name>) the frequency and the
 * stiffness follow from the dimensions of a real string.
 *
 * Inlet 0: external audio excitation signal + messages:
 *          freq <Hz>, note <midi>, decay <sec>, hf_damp <0..1.5>, stiff <0..1>,
 *          pos <0.02..0.98>, gain <v>, bow <0|1> or bow <vel> [pressure],
 *          vel <-2..2>, pressure <0..40>, blend <0..1>, slope <v>, stop, clear
 * Inlet 1: coupled bow velocity signal (0 when unconnected; activates @bow 1 if driven)
 * Inlet 2: coupled bow pressure modulation signal (added to @pressure; 0 when unconnected)
 * Inlet 3: float frequency in Hz
 * Outlet 0: pickup / string audio output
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

constexpr const char* kObj = "gr.phys.res.string~";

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

struct PhysString {
    t_object* owner = nullptr;
    double sr;
    double freq;
    double decay;
    double hf_damp;
    double stiff;
    gramsci::phys::StringDimensions dim;
    double pos;
    double gain;
    double polar;
    double bloom;
    double delay_samples;
    double cur_delay;
    double cur_pos;
    float cur_gain;
    float cur_polar;
    float cur_bloom;
    float target_disp;
    float cur_disp;
    float target_loss_g;
    float cur_loss_g;
    float target_loss_a;
    float cur_loss_a;
    float target_lossB_g;
    float cur_lossB_g;
    float target_lossB_a;
    float cur_lossB_a;
    double bloom_energy;

    // Optional coupled-bow state
    bool bow_enabled;
    t_float bow_vel;
    t_float bow_press;
    t_float bow_blend;
    t_float bow_slope;

    gramsci::phys::FracDelayLagrange3 delay;
    gramsci::phys::FracDelayLagrange3 delayB;
    gramsci::phys::FracDelayLagrange3 excPosDelay;
    gramsci::phys::LossFilterC1C3 loss;
    gramsci::phys::LossFilterC1C3 lossB;
    gramsci::phys::DispersionAllpass disp;
    gramsci::phys::DispersionAllpass dispB;
    gramsci::phys::OnePole dcBlockLP;
    gramsci::phys::OnePole excDCLP;
    gramsci::phys::BowedString bowed;

};

void configureString(PhysString* x, bool snap = false) {
    if (x->sr <= 0.0) return;
    const double f = std::clamp(x->freq, 15.0, 0.42 * x->sr);
    gramsci::phys::DispersionAllpass tmpDisp;
    tmpDisp.setStiffness(x->stiff);
    x->target_disp = tmpDisp.coeff;

    const double period = x->sr / f;
    const double dispDelay = tmpDisp.phaseDelayAt(f, x->sr);
    x->delay_samples = std::max(2.0, period - dispDelay - 0.5);

    gramsci::phys::LossFilterC1C3 tmpLoss;
    tmpLoss.configure(period, x->decay, x->hf_damp, x->sr);
    x->target_loss_g = tmpLoss.g;
    x->target_loss_a = tmpLoss.a;

    // Orthogonal polarization (aftersound): longer decay, slightly softer HF damping
    gramsci::phys::LossFilterC1C3 tmpLossB;
    const double afterDecay = std::clamp(x->decay * (1.5 + 1.5 * x->polar), 0.02, 45.0);
    tmpLossB.configure(period, afterDecay, x->hf_damp * 0.7, x->sr);
    x->target_lossB_g = tmpLossB.g;
    x->target_lossB_a = tmpLossB.a;

    if (snap) {
        x->cur_delay = x->delay_samples;
        x->cur_pos = x->pos;
        x->cur_gain = static_cast<float>(x->gain);
        x->cur_polar = static_cast<float>(x->polar);
        x->cur_bloom = static_cast<float>(x->bloom);
        x->cur_disp = x->target_disp;
        x->cur_loss_g = x->target_loss_g;
        x->cur_loss_a = x->target_loss_a;
        x->cur_lossB_g = x->target_lossB_g;
        x->cur_lossB_a = x->target_lossB_a;
        x->disp.coeff = x->target_disp;
        x->dispB.coeff = x->target_disp;
        x->loss.g = x->target_loss_g;
        x->loss.a = x->target_loss_a;
        x->lossB.g = x->target_lossB_g;
        x->lossB.a = x->target_lossB_a;
    }
    x->dcBlockLP.setLowpass(12.0, x->sr);
    x->excDCLP.setLowpass(15.0, x->sr);

    x->bowed.configure(f, std::clamp(x->pos, 0.03, 0.5), x->decay, x->hf_damp, x->stiff, snap);
}

void string_freq_inlet3(PhysString* x, t_floatarg f) {
    if (f > 10.0f) {
        x->dim.length = 0.0;
        x->freq = static_cast<double>(f);
        configureString(x);
    }
}

bool applyMessage(PhysString* x, const std::string& key, int argc, t_atom* argv) {
    if (x->dim.set(x->owner, kObj, key, argc, argv)) {
        x->dim.apply(x->freq, x->stiff, x->sr);
        configureString(x);
        return true;
    }
    if ((key == "freq" || key == "note") && argc >= 1) x->dim.length = 0.0;
    if (key == "freq" && argc >= 1) {
        x->freq = std::max(15.0, static_cast<double>(atom_getfloat(argv)));
        configureString(x);
    } else if (key == "note" && argc >= 1) {
        x->freq = midiToHz(static_cast<double>(atom_getfloat(argv)));
        configureString(x);
    } else if (key == "decay" && argc >= 1) {
        x->decay = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.02, 30.0);
        configureString(x);
    } else if (key == "hf_damp" && argc >= 1) {
        x->hf_damp = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.5);
        configureString(x);
    } else if (key == "stiff" && argc >= 1) {
        x->stiff = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
        configureString(x);
    } else if (key == "pos" && argc >= 1) {
        x->pos = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.02, 0.98);
        configureString(x);
    } else if ((key == "gain" || key == "amp") && argc >= 1) {
        x->gain = std::max(0.0, static_cast<double>(atom_getfloat(argv)));
    } else if (key == "polar" && argc >= 1) {
        x->polar = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
        configureString(x);
    } else if (key == "bloom" && argc >= 1) {
        x->bloom = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
    } else if (key == "bow") {
        if (argc == 1) {
            x->bow_enabled = (atom_getfloat(argv) != 0.0f);
        } else if (argc >= 2) {
            x->bow_enabled = true;
            x->bow_vel = std::clamp(atom_getfloat(argv), -2.0f, 2.0f);
            x->bow_press = std::clamp(atom_getfloat(argv + 1), 0.0f, 40.0f);
        }
    } else if (key == "vel" && argc >= 1) {
        x->bow_enabled = true;
        x->bow_vel = std::clamp(atom_getfloat(argv), -2.0f, 2.0f);
    } else if ((key == "pressure" || key == "force") && argc >= 1) {
        x->bow_press = std::clamp(atom_getfloat(argv), 0.0f, 40.0f);
    } else if (key == "blend" && argc >= 1) {
        x->bow_blend = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "mode" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
        const std::string m = stripAt(atom_getsymbol(argv)->s_name);
        if (m == "rosin") x->bow_blend = 0.0f;
        else if (m == "creak") x->bow_blend = 1.0f;
    } else if ((key == "slope" || key == "rosin") && argc >= 1) {
        x->bow_slope = std::clamp(atom_getfloat(argv), 0.5f, 20.0f);
    } else if (key == "stop") {
        x->bow_vel = 0.0f;
    } else if (key == "clear" || key == "panic") {
        x->delay.reset();
        x->delayB.reset();
        x->excPosDelay.reset();
        x->loss.reset();
        x->lossB.reset();
        x->disp.reset();
        x->dispB.reset();
        x->dcBlockLP.reset();
        x->excDCLP.reset();
        x->bowed.reset();
        x->bloom_energy = 0.0;
    } else {
        return false;
    }
    return true;
}

t_int* string_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysString*>(w[1]);
    auto* inExt = reinterpret_cast<t_sample*>(w[2]);
    auto* inBowVel = reinterpret_cast<t_sample*>(w[3]);
    auto* inBowPress = reinterpret_cast<t_sample*>(w[4]);
    auto* outSig = reinterpret_cast<t_sample*>(w[5]);
    auto* outBr = reinterpret_cast<t_sample*>(w[6]);
    const int n = static_cast<int>(w[7]);

    const double smoothAlpha = 1.0 - std::exp(-1.0 / std::max(1.0, x->sr * 0.015));
    const float alphaF = static_cast<float>(smoothAlpha);
    const float targetGain = static_cast<float>(x->gain);

    if (!x->bow_enabled) {
        for (int i = 0; i < n; ++i) {
            if (std::fabs(static_cast<float>(inBowVel[i])) > 1e-5f) {
                x->bow_enabled = true;
                break;
            }
        }
    }

    if (x->bow_enabled) {
        const float baseP = static_cast<float>(x->bow_press);
        const float msgV = static_cast<float>(x->bow_vel);
        const float slope = static_cast<float>(x->bow_slope);
        const float bl = static_cast<float>(x->bow_blend);

        for (int i = 0; i < n; ++i) {
            x->cur_gain += alphaF * (targetGain - x->cur_gain);
            const float g = x->cur_gain;
            const float sigV = static_cast<float>(inBowVel[i]);
            const float vBow = (std::fabs(sigV) > 1e-6f) ? sigV : msgV;
            const float pBow = std::clamp(baseP + static_cast<float>(inBowPress[i]), 0.0f, 40.0f);
            const float ext = static_cast<float>(inExt[i]);
            float br = 0.0f;
            x->bowed.processSample(vBow, pBow, slope, bl, ext, br);
            const float y = gramsci::phys::softLimit(br * g, 0.92f);
            outSig[i] = static_cast<t_sample>(y);
            outBr[i] = static_cast<t_sample>(y);
        }
    } else {
        const double targetDelay = x->delay_samples;
        const double targetPos = x->pos;
        const float targetPolar = static_cast<float>(x->polar);
        const float targetBloom = static_cast<float>(x->bloom);
        const float targetDisp = x->target_disp;
        const float targetLossG = x->target_loss_g;
        const float targetLossA = x->target_loss_a;
        const float targetLossBG = x->target_lossB_g;
        const float targetLossBA = x->target_lossB_a;
        const double bloomAtt = 1.0 - std::exp(-1.0 / std::max(1.0, x->sr * 0.002));
        const double bloomRel = 1.0 - std::exp(-1.0 / std::max(1.0, x->sr * 0.140));
        constexpr double kPi = 3.14159265358979323846;

        for (int i = 0; i < n; ++i) {
            x->cur_delay += smoothAlpha * (targetDelay - x->cur_delay);
            x->cur_pos += smoothAlpha * (targetPos - x->cur_pos);
            x->cur_gain += alphaF * (targetGain - x->cur_gain);
            x->cur_polar += alphaF * (targetPolar - x->cur_polar);
            x->cur_bloom += alphaF * (targetBloom - x->cur_bloom);
            x->cur_disp += alphaF * (targetDisp - x->cur_disp);
            x->cur_loss_g += alphaF * (targetLossG - x->cur_loss_g);
            x->cur_loss_a += alphaF * (targetLossA - x->cur_loss_a);
            x->cur_lossB_g += alphaF * (targetLossBG - x->cur_lossB_g);
            x->cur_lossB_a += alphaF * (targetLossBA - x->cur_lossB_a);

            const double bloomMod = std::clamp(static_cast<double>(x->cur_bloom) * std::min(1.0, x->bloom_energy * 4.0), 0.0, 1.0);
            const float effDisp = std::clamp(x->cur_disp + static_cast<float>(0.05 * bloomMod), 0.0f, 0.85f);
            x->disp.coeff = effDisp;
            x->dispB.coeff = effDisp;
            x->loss.g = x->cur_loss_g;
            x->loss.a = x->cur_loss_a;
            x->lossB.g = x->cur_lossB_g;
            x->lossB.a = x->cur_lossB_a;

            const double dTotal = std::max(2.0, x->cur_delay * (1.0 - 0.008 * bloomMod));
            const double pSym = (x->cur_pos > 0.5) ? (1.0 - x->cur_pos) : x->cur_pos;
            const double dPos = std::max(1.0, dTotal * pSym);
            const float g = x->cur_gain;

            const float rawExc = static_cast<float>(inExt[i]);
            const float excAC = x->excDCLP.processHP(rawExc);
            const float excRefl = x->excPosDelay.read(dPos);
            x->excPosDelay.push(rawExc);
            const float posNorm = static_cast<float>(std::min(2.0, 0.5 / std::max(0.25, std::sin(kPi * pSym))));
            const float combExc = (rawExc - excRefl) * posNorm;
            const float exc = 0.30f * excAC + 0.70f * combExc;

            const float delayed = x->delay.read(dTotal);
            const float damped = x->loss.process(delayed);
            const float dispersed = x->disp.process(damped);

            float loopVal = 0.0f;
            float bridge = 0.0f;
            float pickupRaw = 0.0f;

            if (x->cur_polar > 1e-5f) {
                const float pol = x->cur_polar;
                const double dTotalB = dTotal * (1.0 + 0.0004 * static_cast<double>(pol));
                const float delayedB = x->delayB.read(dTotalB);
                const float dampedB = x->lossB.process(delayedB);
                const float dispersedB = x->dispB.process(dampedB);

                // Passive 2x2 rotation coupling at the bridge termination
                const float theta = 0.035f * pol;
                const float cT = std::cos(theta);
                const float sT = std::sin(theta);
                const float cplA = cT * dispersed - sT * dispersedB;
                const float cplB = sT * dispersed + cT * dispersedB;

                loopVal = gramsci::phys::flushDenormal(exc + cplA);
                const float loopValB = gramsci::phys::flushDenormal(0.12f * pol * exc + cplB);
                x->delay.push(loopVal);
                x->delayB.push(loopValB);

                const float tapPos = x->delay.read(dPos);
                const float tapPosB = x->delayB.read(dPos);
                bridge = damped * 0.5f + 0.28f * pol * (dampedB * 0.5f);
                pickupRaw = ((loopVal - tapPos * 0.7f) + 0.35f * pol * (loopValB - tapPosB * 0.7f)) * g;
            } else {
                loopVal = gramsci::phys::flushDenormal(exc + dispersed);
                x->delay.push(loopVal);

                const float tapPos = x->delay.read(dPos);
                bridge = damped * 0.5f;
                pickupRaw = (loopVal - tapPos * 0.7f) * g;
            }

            const double instEnergy = static_cast<double>(loopVal) * static_cast<double>(loopVal);
            x->bloom_energy += (instEnergy > x->bloom_energy ? bloomAtt : bloomRel) * (instEnergy - x->bloom_energy);

            const float clean = gramsci::phys::softLimit(x->dcBlockLP.processHP(pickupRaw), 0.92f);

            outSig[i] = static_cast<t_sample>(clean);
            outBr[i] = static_cast<t_sample>(bridge * g);
        }
    }

    return w + 8;
}

void string_dsp(PhysString* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        x->bowed.init(sr);
        configureString(x, true);
    }
    dsp_add(string_perform, 7, x, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[3]->s_vec, sp[4]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysString : public gramsci::phys::Box<GrPhysString> {
public:
    static constexpr const char* kName = "gr.phys.res.string~";
    static constexpr const char* kSummarySample = "  0000.0 Hz  decay 00.0 s";

    PhysString s;

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.freq = 220.0;
        s.decay = 4.0;
        s.hf_damp = 0.4;
        s.stiff = 0.0;
        s.pos = 0.23;
        s.gain = 0.6;
        s.polar = 0.0;
        s.bloom = 0.0;
        s.bloom_energy = 0.0;
        s.bow_enabled = false;
        s.bow_vel = 0.0f;
        s.bow_press = 0.28f;
        s.bow_blend = 0.0f;
        s.bow_slope = 6.0f;
        s.delay.reset();
        s.delayB.reset();
        s.excPosDelay.reset();
        s.loss.reset();
        s.lossB.reset();
        s.disp.reset();
        s.dispB.reset();
        s.dcBlockLP.reset();
        s.excDCLP.reset();
        s.bowed.init(s.sr);
        parseCreation(
            [&](int k, const t_atom& a) {
                const double v = static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a)));
                if (k == 0 && v > 10.0) s.freq = v;
                else if (k == 1) s.decay = std::clamp(v, 0.02, 30.0);
                else if (k == 2) s.stiff = std::clamp(v, 0.0, 1.0);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        configureString(&s, true);
        boxSetup(p);
        portsInit(2);
        addSignalInlet();
        addSignalInlet();
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { string_dsp(&s, sp); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 3 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            string_freq_inlet3(&s, atom_getfloat(argv));
            repaint(gramsci::LAYER_MAIN);
        }
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool ok = applyMessage(&s, key, argc, argv);
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("String");
        b.addFloat("Frequency (Hz)", "freq", static_cast<float>(s.freq), 15.0f, 2000.0f);
        b.addFloat("MIDI note", "note", static_cast<float>(69.0 + 12.0 * std::log2(std::max(15.0, s.freq) / 440.0)), 12.0f, 108.0f);
        b.addFloat("Decay (s)", "decay", static_cast<float>(s.decay), 0.02f, 30.0f);
        b.addFloat("High-frequency damping", "hf_damp", static_cast<float>(s.hf_damp), 0.0f, 1.5f);
        b.addFloat("Stiffness", "stiff", static_cast<float>(s.stiff), 0.0f, 1.0f);
        b.addFloat("Excitation / pickup position", "pos", static_cast<float>(s.pos), 0.02f, 0.98f);
        b.addFloat("Output gain", "gain", static_cast<float>(s.gain), 0.0f, 4.0f);
        b.addFloat("Dual polarization (aftersound)", "polar", static_cast<float>(s.polar), 0.0f, 1.0f);
        b.addFloat("Dynamic pitch bloom", "bloom", static_cast<float>(s.bloom), 0.0f, 1.0f);
        s.dim.properties(b);
        b.section("Coupled bow");
        b.addBool("Bow on (friction junction in the loop)", "bow", s.bow_enabled);
        b.addFloat("Pressure", "pressure", s.bow_press, 0.0f, 40.0f);
        b.addFloat("Rosin slope", "slope", s.bow_slope, 0.5f, 20.0f);
        b.addFloat("Blend (0 rosin, 1 creak)", "blend", s.bow_blend, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  %.1f Hz  decay %.1f s", s.freq, s.decay); }
};

namespace {
void registerPhysString() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysString::registerClass("gr.phys.res.string~", true, CLASS_DEFAULT);
    GrPhysString::registerAlias("gr.phys.string~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2eres0x2estring_tilde(void) { registerPhysString(); }
extern "C" void setup_gr0x2ephys0x2eres0x2estring0x7e(void) { registerPhysString(); }
extern "C" void setup_gr0x2ephys0x2estring_tilde(void) { registerPhysString(); }
extern "C" void setup_gr0x2ephys0x2estring0x7e(void) { registerPhysString(); }
