/**
 * @file phys_fdnbody_tilde.cpp
 * @brief gr.phys.fdnbody~ - FDN resonant body / soundboard with C1/C3 losses
 *
 * Models a resonant wooden/metallic soundboard or acoustic enclosure using an
 * 8-line Householder FDN (feedback delay network) with per-line C1/C3 frequency-dependent damping.
 * The delay lengths are fixed in time (they scale with the sample rate), so the sound does not
 * change with the audio rate.
 *
 * Inlet 0: audio input (mono or multichannel; even channels feed the even lines, odd channels the
 *          odd lines) + messages: size <0.15..6>, decay <sec>, hf_damp <0..1.5>, mix <0..1>,
 *          gain <v>, clear
 * Inlet 1: float body size
 * Outputs (@outs, fixed when the object is created):
 *   2 (default)  two outlets: left (even lines) and right (odd lines)
 *   4 or 8       one multichannel outlet with that many channels. The channels are the 8 lines
 *                (8) or pairs of lines (4); even channels are the left side, odd the right.
 *
 * It has a compact box and a properties panel (declared once in declareProperties).
 * Attributes: @size @decay @hf_damp @mix @gain @outs @theme @keep.
 */

#include "gramsci.hpp"
#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

using gramsci::phys::clampd;

class GrPhysFdnBody : public gramsci::phys::Box<GrPhysFdnBody> {
public:
    static constexpr const char* kName = "gr.phys.res.fdn~";
    static constexpr const char* kSummarySample = "  size 0.00  T60 00.0 s";
    static constexpr double kSizeMin = 0.15, kSizeMax = 6.0;
    static constexpr double kDecayMin = 0.02, kDecayMax = 20.0;
    static constexpr double kHfMax = 1.5;

    double size = 1.0, decay = 0.8, hf_damp = 0.45, mix = 0.5, gain = 1.0;
    int outs = 2;               // wanted channels (2, 4 or 8); read at creation
    int outs_made = 2;          // the outlets that exist
    double sr = 44100.0;

    // DSP
    gramsci::phys::BodyFDN fdn;
    std::atomic<bool> reconfigure{true};
    std::atomic<bool> clear_req{false};
    const t_sample* in_vec = nullptr;
    t_sample* out_vec = nullptr;
    int block = 64, in_chans = 1;

    static int snapOuts(float v) {
        return v >= 6.0f ? 8 : v >= 3.0f ? 4 : 2;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        size = clampd(p.getFloat("size", p.getPositionalFloat(0, 1.0f)), kSizeMin, kSizeMax);
        decay = clampd(p.getFloat("decay", p.getPositionalFloat(1, 0.8f)), kDecayMin, kDecayMax);
        mix = clampd(p.getFloat("mix", p.getPositionalFloat(2, 0.5f)), 0.0, 1.0);
        hf_damp = clampd(p.getFloat("hf_damp hfdamp", 0.45f), 0.0, kHfMax);
        gain = std::max(0.0, static_cast<double>(p.getFloat("gain amp", 1.0f)));
        outs = outs_made = snapOuts(p.getFloat("outs", 2.0f));
        sr = sys_getsr() > 0 ? sys_getsr() : 44100.0;
        fdn.reset();

        boxSetup(p);
        createDspOutlets(outs_made > 2 ? 1 : 2);
        createInlets(2);
    }

    // -------------------------------------------------------------------- DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        block = sp[0]->s_n;
        in_chans = std::max(1, sp[0]->s_nchans);
        in_vec = sp[0]->s_vec;
        if (outs_made > 2) {
            signal_setmultiout(&sp[1], outs_made);
            out_vec = sp[1]->s_vec;
        } else {
            signal_setmultiout(&sp[1], 1);
            signal_setmultiout(&sp[2], 1);
            out_vec = sp[1]->s_vec;
            out_r_ = sp[2]->s_vec;
        }
        reconfigure.store(true);
        dsp_add(&GrPhysFdnBody::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPhysFdnBody*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        if (reconfigure.exchange(false)) fdn.configure(sr, size, decay, hf_damp);
        if (clear_req.exchange(false)) fdn.reset();

        const int n = block;
        const float wet = static_cast<float>(mix);
        const float dry = 1.0f - wet;
        const float g = static_cast<float>(gain);
        const float mcNorm = (in_chans > 2) ? (1.0f / std::sqrt(static_cast<float>(in_chans) * 0.5f)) : 1.0f;
        const int N = outs_made;
        // each channel is the sum of 8/N lines, scaled so that every channel has the level of one side of the stereo pair
        const float lineGain = 0.5f / std::sqrt(8.0f / static_cast<float>(N));
        std::array<float, gramsci::phys::BodyFDN::kLines> tap;

        for (int i = 0; i < n; ++i) {
            float inL = 0.0f, inR = 0.0f;
            if (in_chans == 1) {
                inL = inR = static_cast<float>(in_vec[i]);
            } else {
                for (int c = 0; c < in_chans; ++c) {
                    const float s = static_cast<float>(in_vec[c * n + i]);
                    if ((c & 1) == 0) inL += s;
                    else inR += s;
                }
                inL *= mcNorm;
                inR *= mcNorm;
            }
            fdn.processTaps(inL, inR, tap);

            if (N == 2) {
                const float bL = 0.25f * (tap[0] + tap[2] + tap[4] + tap[6]);
                const float bR = 0.25f * (tap[1] + tap[3] + tap[5] + tap[7]);
                out_vec[i] = static_cast<t_sample>((dry * inL + wet * bL) * g);
                out_r_[i] = static_cast<t_sample>((dry * inR + wet * bR) * g);
            } else {
                for (int c = 0; c < N; ++c) {
                    float b = 0.0f;
                    for (int l = c; l < 8; l += N) b += tap[static_cast<size_t>(l)];
                    const float d = (c & 1) == 0 ? inL : inR;
                    out_vec[c * n + i] = static_cast<t_sample>((dry * d + wet * lineGain * b) * g);
                }
            }
        }
    }

    // --------------------------------------------------------------- messages
    // inlet 1: the body size
    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setParam("size", argc, argv);
    }

    // shared by messages, the restore of the patch and the properties panel
    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool has = argc >= 1 && argv[0].a_type == A_FLOAT;
        const double v = has ? static_cast<double>(atom_getfloat(argv)) : 0.0;
        if (key == "clear") {
            clear_req.store(true);
            return true;
        }
        if (!has) return key == "size" || key == "decay" || key == "hf_damp" || key == "mix" || key == "gain" ||
                         key == "amp" || key == "outs";
        if (key == "size") size = clampd(v, kSizeMin, kSizeMax), reconfigure.store(true);
        else if (key == "decay") decay = clampd(v, kDecayMin, kDecayMax), reconfigure.store(true);
        else if (key == "hf_damp") hf_damp = clampd(v, 0.0, kHfMax), reconfigure.store(true);
        else if (key == "mix") mix = clampd(v, 0.0, 1.0);
        else if (key == "gain" || key == "amp") gain = std::max(0.0, v);
        else if (key == "outs") {
            outs = snapOuts(static_cast<float>(v));
            if (outs != outs_made && !restoringState())
                post("%s: @outs %d takes effect when the object is created again (retype the box or reopen the patch)",
                     kName, outs);
        } else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    // ------------------------------------------------------------- properties
    void declareProperties(PropertyBuilder& b) {
        b.section("Body");
        b.addFloat("Size (scales the delay lengths)", "size", static_cast<float>(size), static_cast<float>(kSizeMin),
                   static_cast<float>(kSizeMax));
        b.addFloat("Decay, T60 of the low frequencies (s)", "decay", static_cast<float>(decay),
                   static_cast<float>(kDecayMin), static_cast<float>(kDecayMax));
        b.addFloat("High-frequency damping", "hf_damp", static_cast<float>(hf_damp), 0.0f, static_cast<float>(kHfMax));

        b.section("Output");
        b.addFloat("Dry/wet mix", "mix", static_cast<float>(mix), 0.0f, 1.0f);
        b.addFloat("Output gain", "gain", static_cast<float>(gain), 0.0f, 8.0f);
        b.addInt("Output channels (2 = left and right outlets, 4 or 8 = one multichannel outlet; "
                 "applies when the object is created again)", "outs", outs, 2, 8);

        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* out, size_t n) const {
        std::snprintf(out, n, "  size %.2f  T60 %.1f s", size, decay);
    }

private:
    t_sample* out_r_ = nullptr;
};

namespace {
void registerPhysFdnBody() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysFdnBody::registerClass("gr.phys.res.fdn~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    GrPhysFdnBody::registerAlias("gr.phys.fdnbody~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2eres0x2efdn_tilde(void) { registerPhysFdnBody(); }
extern "C" void setup_gr0x2ephys0x2eres0x2efdn0x7e(void) { registerPhysFdnBody(); }
extern "C" void setup_gr0x2ephys0x2efdnbody_tilde(void) { registerPhysFdnBody(); }
extern "C" void setup_gr0x2ephys0x2efdnbody0x7e(void) { registerPhysFdnBody(); }
