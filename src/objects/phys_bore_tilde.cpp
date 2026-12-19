/**
 * @file phys_bore_tilde.cpp
 * @brief gr.phys.bore~ - bidirectional multi-segment acoustic waveguide tube (no GUI)
 *
 * Models an air column (1 to 8 cylindrical segments coupled sample-by-sample
 * via Kelly-Lochbaum junctions) with visco-thermal damping and open/closed end
 * reflections. Supports external signal excitation on inlet 0 OR sample-accurate
 * coupled wind excitation (@exc blow | singlereed | doublereed).
 *
 * A gr.phys.jet~ patched into inlet 0 replaces the excitation: the air jet and the air column are
 * then computed together, sample by sample: the note rises with the breath and jumps to the next
 * register while it sounds. The mouth end is open (in_refl and exc are ignored);
 * refl > 0 gives a stopped pipe (odd harmonics, an octave lower).
 *
 * With length <m> (and diameter <mm>, temp <C>) the frequency follows from the pipe.
 *
 * With a jet, holes set by the hole or holes messages are real side holes (cross-fingerings,
 * half-holing, multiphonics); noholes removes them. Without a jet, an open hole only shortens the tube.
 *
 * Inlet 0: pressure excitation excitation signal + messages:
 *          freq <Hz>, note <midi>, areas <a0 [a1 ...]>, hole <idx> <pos> <open> [size],
 *          holes <o0 [o1 ...]>, noholes,
 *          holepos <idx> <pos>, holeopen <idx> <open>, holesize <idx> <size>, refl <-1..1>, in_refl <-1..1>, decay <sec>, hf_damp <0..1.5>,
 *          gain <v>, exc <external|blow|singlereed|doublereed|brass>, pressure <0..2>,
 *          emb <0.25..4>, stiff <0..1>, noise <0..2>, stop, clear
 * Inlet 1: coupled pressure modulation signal (0 when unconnected)
 * Inlet 2: float fundamental frequency in Hz
 * Outlet 0: radiated sound from the far end
 * Outlet 1: reflected pressure wave returning to the input end
 */

#include "gr_jet_link.h"
#include "gr_phys.h"
#include "gr_phys_box.h"
#include "gr_phys_link.h"
#include "gr_tube.h"
#include "gr_wind.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <new>
#include <string>

namespace {

constexpr int kMaxSegs = 8;
constexpr int kMaxHoles = gramsci::phys::kToneHoles;
constexpr const char* kObj = "gr.phys.res.bore~";

using Tonehole = gramsci::phys::ToneHoleSpec;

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

struct BoreSegment {
    gramsci::phys::FracDelayLagrange3 fwd;
    gramsci::phys::FracDelayLagrange3 bwd;
    gramsci::phys::LossFilterC1C3 lossF;
    gramsci::phys::LossFilterC1C3 lossB;
    double area = 1.0;
    double segDelay = 10.0;

    void reset() {
        fwd.reset();
        bwd.reset();
        lossF.reset();
        lossB.reset();
    }
};

struct PhysBore {
    t_object* owner = nullptr;
    double sr;
    double freq;
    double decay;
    double hf_damp;
    double end_refl;
    double in_refl;
    double gain;
    double length_m;       // 0 = the frequency is given in Hz
    double diameter_mm;
    double celsius;
    int n_segs;
    bool auto_areas;   // true when the segment areas were set by a wind mode, not by the user

    // Coupled wind excitation mode: 0=external, 1=blow, 2=singlereed, 3=doublereed, 4=brass
    int exc_mode;
    t_float pressure;
    t_float emb;
    t_float stiff;
    t_float noise;
    double target_hole_shift;
    double smooth_hole_shift;
    std::array<Tonehole, kMaxHoles> holes;

    std::array<BoreSegment, kMaxSegs> segs;
    std::array<gramsci::phys::ScatteringJunction2, kMaxSegs> juncs;
    gramsci::phys::OnePole radHP;
    gramsci::phys::CoupledWindExciter wind;

    // a gr.phys.jet~ patched into inlet 0
    int in_chans;
    bool linked;
    double jet_cutoff;
    double jet_mouth;                    // metres the player adds at the mouth
    gramsci::phys::wind::JetDrive jet;
    gramsci::phys::wind::Lowpass mouth;   // reflection at the open mouth
    // with a jet and at least one hole, the tube has real side holes (gr_tube.h)
    gramsci::phys::ToneTube tube;
    gramsci::phys::LossFilterC1C3 tubeLossF, tubeLossB;
    std::array<double, kMaxHoles> open_now;
    double tube_one_way;
};

bool realHoles(const PhysBore* x) {
    if (!x->linked) return false;
    for (const auto& h : x->holes)
        if (h.present) return true;
    return false;
}

void layoutTube(PhysBore* x) {
    auto holes = x->holes;
    for (int i = 0; i < kMaxHoles; ++i) holes[i].open = x->open_now[i];
    std::array<double, kMaxSegs> areas{};
    for (int i = 0; i < x->n_segs; ++i) areas[i] = x->segs[i].area;
    x->tube.layout(x->sr, x->tube_one_way, x->diameter_mm * 0.001, 0.003, areas.data(), x->n_segs, holes);
}

void updateHoleTarget(PhysBore* x) {
    double effLen = 1.0;
    for (int i = 0; i < kMaxHoles; ++i) {
        const auto& h = x->holes[i];
        const double effOpen = std::clamp(h.open, 0.0, 1.0) * std::clamp(h.size, 0.05, 1.0);
        if (effOpen > 1e-4) {
            const double lenI = h.pos + (1.0 - h.pos) * (1.0 - effOpen);
            effLen = std::min(effLen, lenI);
        }
    }
    x->target_hole_shift = 1.0 / std::clamp(effLen, 0.15, 1.0);
}

constexpr double kTuneSingleReed = 1.021;
constexpr double kTuneBrass = 1.24;

void configureBore(PhysBore* x) {
    if (x->sr <= 0.0) return;
    if (x->length_m > 0.0)     // a pipe of that length, closed at one end when the reflections differ in sign
        x->freq = std::clamp(gramsci::phys::pipeFreq(x->length_m, x->diameter_mm * 0.0005,
                                                     x->linked ? x->end_refl > 0.0 : (x->end_refl * x->in_refl) < 0.0,
                                                     gramsci::phys::soundSpeedAt(x->celsius)),
                             20.0, 8000.0);
    // The built-in conical profiles (doublereed, brass) sound flat with the cylinder length
    // formula: the area junctions lengthen the resonance. These measured factors put the
    // fundamental back on @freq; user-defined areas are left as they are.
    double tune = 1.0;
    if (x->linked) {
        tune = 1.0;
    } else if (x->auto_areas && x->exc_mode == 3) {
        // the flattening of the double-reed cone grows with pitch (measured: x0.61 at 147 Hz,
        // x0.55 at 440 Hz); this curve, fitted in log frequency, puts 110..440 Hz back in tune
        const double l = std::log(std::max(20.0, x->freq) / 147.0);
        tune = std::exp(0.5295 + 0.1034 * l + 0.0733 * l * l);
    } else if (x->auto_areas && x->exc_mode == 4) {
        tune = kTuneBrass;
    }
    else if (x->exc_mode == 2 && x->n_segs == 1) tune = kTuneSingleReed;   // reed compliance lowers the pitch
    const bool tube = realHoles(x);      // the holes are in the tube itself, not in the pitch
    const double f = std::clamp(x->freq * (tube ? 1.0 : x->smooth_hole_shift) * tune, 20.0, 0.38 * x->sr);
    const bool phaseFlip = x->linked ? x->end_refl > 0.0 : (x->end_refl * x->in_refl) < 0.0;
    double totalOneWay = phaseFlip ? (x->sr / (4.0 * f)) : (x->sr / (2.0 * f));
    if (x->linked) {
        const double cut = std::max(x->jet_cutoff, 3.0 * f);
        x->mouth.set(cut, x->sr);
        x->jet.tune(f);
        // what else delays the loop: in each direction, every segment reads one sample late and
        // has a loss filter
        const double a = std::clamp(0.05 + 0.42 * x->hf_damp, 0.0, 0.85);
        const double w = gramsci::phys::kTwoPi * f / x->sr;
        const double lossDelay = std::atan2(a * std::sin(w), 1.0 - a * std::cos(w)) / w;
        totalOneWay -= 0.5 * x->mouth.phaseDelay(f, x->sr) + x->n_segs * (1.0 + lossDelay);
        totalOneWay += x->jet_mouth / gramsci::phys::soundSpeedAt(x->celsius) * x->sr;
        if (tube) {
            // one loss filter in each direction, whatever the number of pieces
            x->tube_one_way = phaseFlip ? x->sr / (4.0 * f) : x->sr / (2.0 * f);
            x->tube_one_way += x->jet_mouth / gramsci::phys::soundSpeedAt(x->celsius) * x->sr
                               - 0.5 * x->mouth.phaseDelay(f, x->sr) - lossDelay;
            x->tubeLossF.configure(x->sr / f, x->decay, x->hf_damp, x->sr);
            x->tubeLossB.configure(x->sr / f, x->decay, x->hf_damp, x->sr);
            layoutTube(x);
        }
    }
    const double perSeg = std::max(1.5, totalOneWay / static_cast<double>(x->n_segs));

    for (int i = 0; i < x->n_segs; ++i) {
        x->segs[i].segDelay = perSeg;
        x->segs[i].lossF.configure(perSeg * 2.0, x->decay, x->hf_damp, x->sr);
        x->segs[i].lossB.configure(perSeg * 2.0, x->decay, x->hf_damp, x->sr);
        if (i + 1 < x->n_segs) {
            const float zRatio = static_cast<float>(x->segs[i].area / std::max(0.01, x->segs[i + 1].area));
            x->juncs[i].setImpedanceRatio(zRatio);
        }
    }
    x->radHP.setLowpass(140.0, x->sr);
}

void bore_freq_inlet2(PhysBore* x, t_floatarg f) {
    if (f > 15.0f) {
        x->length_m = 0.0;
        x->freq = static_cast<double>(f);
        configureBore(x);
    }
}

// Back to a single cylinder when the segments came from a conical wind mode
void cylinderIfAuto(PhysBore* x) {
    if (!x->auto_areas) return;
    x->n_segs = 1;
    x->segs[0].area = 1.0;
    x->auto_areas = false;
}

bool applyMessage(PhysBore* x, const std::string& key, int argc, t_atom* argv) {
    if ((key == "freq" || key == "note") && argc >= 1) x->length_m = 0.0;
    if (key == "length" && argc >= 1) {
        const double v = static_cast<double>(atom_getfloat(argv));
        x->length_m = v <= 0.0 ? 0.0 : std::clamp(v, 0.02, 20.0);
        configureBore(x);
    } else if (key == "diameter" && argc >= 1) {
        x->diameter_mm = std::clamp(static_cast<double>(atom_getfloat(argv)), 1.0, 500.0);
        configureBore(x);
    } else if (key == "temp" && argc >= 1) {
        x->celsius = std::clamp(static_cast<double>(atom_getfloat(argv)), -50.0, 60.0);
        configureBore(x);
    } else if (key == "freq" && argc >= 1) {
        x->freq = std::max(20.0, static_cast<double>(atom_getfloat(argv)));
        configureBore(x);
    } else if (key == "note" && argc >= 1) {
        x->freq = midiToHz(static_cast<double>(atom_getfloat(argv)));
        configureBore(x);
    } else if (key == "areas" && argc >= 1) {
        x->n_segs = std::clamp(argc, 1, kMaxSegs);
        x->auto_areas = false;
        for (int i = 0; i < x->n_segs; ++i) {
            x->segs[i].area = std::max(0.05, static_cast<double>(atom_getfloat(argv + i)));
        }
        configureBore(x);
    } else if (key == "refl" && argc >= 1) {
        x->end_refl = std::clamp(static_cast<double>(atom_getfloat(argv)), -0.995, 0.995);
        configureBore(x);
    } else if (key == "in_refl" && argc >= 1) {
        x->in_refl = std::clamp(static_cast<double>(atom_getfloat(argv)), -0.995, 0.995);
        configureBore(x);
    } else if (key == "decay" && argc >= 1) {
        x->decay = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.02, 20.0);
        configureBore(x);
    } else if (key == "hf_damp" && argc >= 1) {
        x->hf_damp = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.5);
        configureBore(x);
    } else if ((key == "gain" || key == "amp") && argc >= 1) {
        x->gain = std::max(0.0, static_cast<double>(atom_getfloat(argv)));
    } else if ((key == "exc" || key == "mode") && argc >= 1 && argv[0].a_type == A_SYMBOL) {
        const std::string m = stripAt(atom_getsymbol(argv)->s_name);
        if (m == "external" || m == "ext" || m == "none") {
            x->exc_mode = 0;
        } else if (m == "blow" || m == "jet") {
            x->exc_mode = 1;
            cylinderIfAuto(x);
            x->in_refl = -0.92;
            x->end_refl = -0.92;
            configureBore(x);
        } else if (m == "singlereed" || m == "reed") {
            x->exc_mode = 2;
            cylinderIfAuto(x);
            x->in_refl = 0.92;
            x->end_refl = -0.92;
            configureBore(x);
        } else if (m == "doublereed") {
            x->exc_mode = 3;
            x->in_refl = 0.92;
            x->end_refl = -0.92;
            if (x->n_segs == 1 || x->auto_areas) {
                x->n_segs = 4;
                x->auto_areas = true;
                x->segs[0].area = 0.5;
                x->segs[1].area = 0.85;
                x->segs[2].area = 1.35;
                x->segs[3].area = 2.1;
            }
            configureBore(x);
        } else if (m == "brass" || m == "lip") {
            x->exc_mode = 4;
            x->in_refl = 0.88;
            x->end_refl = -0.88;
            if (x->n_segs == 1 || x->auto_areas) {
                x->n_segs = 4;
                x->auto_areas = true;
                x->segs[0].area = 0.5;
                x->segs[1].area = 0.85;
                x->segs[2].area = 1.4;
                x->segs[3].area = 2.4;
            }
            configureBore(x);
        } else {
            pd_error(x->owner, "%s: unknown exc mode '%s'", kObj, m.c_str());
        }
    } else if (key == "pressure" && argc >= 1) {
        x->pressure = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if ((key == "emb" || key == "embouchure") && argc >= 1) {
        x->emb = std::clamp(atom_getfloat(argv), 0.25f, 4.0f);
    } else if (key == "stiff" && argc >= 1) {
        x->stiff = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "noise" && argc >= 1) {
        x->noise = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if (key == "hole" && argc >= 3) {
        const int idx = std::clamp(static_cast<int>(atom_getfloat(argv)), 0, kMaxHoles - 1);
        x->holes[idx].pos = std::clamp(static_cast<double>(atom_getfloat(argv + 1)), 0.1, 0.98);
        x->holes[idx].open = std::clamp(static_cast<double>(atom_getfloat(argv + 2)), 0.0, 1.0);
        if (argc >= 4) {
            x->holes[idx].size = std::clamp(static_cast<double>(atom_getfloat(argv + 3)), 0.05, 1.0);
        }
        x->holes[idx].present = true;
        updateHoleTarget(x);
        configureBore(x);
    } else if (key == "holes" && argc >= 1) {
        const int count = std::min(argc, kMaxHoles);
        for (int i = 0; i < count; ++i) {
            x->holes[i].open = std::clamp(static_cast<double>(atom_getfloat(argv + i)), 0.0, 1.0);
            x->holes[i].present = true;
        }
        updateHoleTarget(x);
        configureBore(x);
    } else if ((key == "holepos" || key == "holeopen" || key == "holesize") && argc >= 2) {
        // one aspect of one hole, for a control each
        const int idx = std::clamp(static_cast<int>(atom_getfloat(argv)), 0, kMaxHoles - 1);
        const double v = static_cast<double>(atom_getfloat(argv + 1));
        Tonehole& h = x->holes[idx];
        if (key == "holepos") h.pos = std::clamp(v, 0.1, 0.98);
        else if (key == "holeopen") h.open = std::clamp(v, 0.0, 1.0);
        else h.size = std::clamp(v, 0.05, 1.0);
        h.present = true;
        updateHoleTarget(x);
        configureBore(x);
    } else if (key == "noholes") {
        for (auto& h : x->holes) {
            h.present = false;
            h.open = 0.0;
        }
        updateHoleTarget(x);
        configureBore(x);
    } else if (key == "stop") {
        x->pressure = 0.0f;
    } else if (key == "clear" || key == "panic") {
        for (auto& s : x->segs) s.reset();
        x->radHP.reset();
        x->wind.reset();
        x->jet.reset();
        x->mouth.reset();
        x->tube.reset();
    } else {
        return false;
    }
    return true;
}

t_int* bore_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysBore*>(w[1]);
    auto* in = reinterpret_cast<t_sample*>(w[2]);
    auto* inPressMod = reinterpret_cast<t_sample*>(w[3]);
    auto* outRad = reinterpret_cast<t_sample*>(w[4]);
    auto* outRefl = reinterpret_cast<t_sample*>(w[5]);
    const int n = static_cast<int>(w[6]);

    namespace jl = gramsci::phys::wind::jetlink;
    namespace plink = gramsci::phys::link;
    const bool linked = jl::present(in, x->in_chans, n);
    const bool physLinked = !linked && plink::present(in, x->in_chans, n);
    const double cutoff = linked ? jl::read(in, n, jl::kCutoff, 0) : x->jet_cutoff;
    const double mouthLength = linked ? jl::read(in, n, jl::kMouth, 0) : 0.0;
    if (linked != x->linked || (linked && (cutoff != x->jet_cutoff || mouthLength != x->jet_mouth))) {
        x->jet_mouth = mouthLength;
        x->linked = linked;
        x->jet_cutoff = cutoff;
        configureBore(x);
    }
    const bool tube = realHoles(x);
    const double period = x->sr / std::max(20.0, x->freq * (tube ? 1.0 : x->smooth_hole_shift));

    // the fingers move in about 15 ms
    {
        const double glide = 1.0 - std::exp(-static_cast<double>(n) / std::max(1.0, x->sr * 0.015));
        bool moved = false;
        for (int i = 0; i < kMaxHoles; ++i) {
            const double d = x->holes[i].open - x->open_now[i];
            if (std::fabs(d) < 1e-6) continue;
            x->open_now[i] = std::fabs(d) < 1e-3 ? x->holes[i].open : x->open_now[i] + glide * d;
            moved = true;
        }
        if (moved && tube) layoutTube(x);
    }

    // Smooth tonehole length transition (~25 ms) so half-hole slides never click
    if (std::fabs(x->target_hole_shift - x->smooth_hole_shift) > 1e-5) {
        const double alpha = 1.0 - std::exp(-static_cast<double>(n) / std::max(1.0, x->sr * 0.025));
        x->smooth_hole_shift += alpha * (x->target_hole_shift - x->smooth_hole_shift);
        configureBore(x);
    }

    const int ns = x->n_segs;
    const float rEnd = static_cast<float>(x->end_refl);
    const float rIn = static_cast<float>(x->in_refl);
    const float g = static_cast<float>(x->gain);
    const int emode = x->exc_mode;
    const float baseP = static_cast<float>(x->pressure);
    const float emb = static_cast<float>(x->emb);
    const float stf = static_cast<float>(x->stiff);
    const float nse = static_cast<float>(x->noise);
    const double fq = x->freq;

    for (int i = 0; tube && i < n; ++i) {
        const float nearRefl = x->tubeLossB.process(static_cast<float>(x->tube.read()));
        const gramsci::phys::wind::JetDrive::Shape shape{
            jl::read(in, n, jl::kJet, i), jl::read(in, n, jl::kOffset, i), jl::read(in, n, jl::kGain, i),
            jl::read(in, n, jl::kNoise, i)};
        const double intoTube = x->jet.process(-0.98 * x->mouth.process(nearRefl), static_cast<double>(inPressMod[i]),
                                               jl::read(in, n, jl::kBreath, i), period, shape);
        const float farWave = static_cast<float>(x->tube.farEnd());
        x->tube.write(intoTube, x->tubeLossF.process(farWave) * rEnd);
        const float radiated = x->radHP.processHP(farWave * (1.0f - std::fabs(rEnd) * 0.5f));
        const double sound = 0.7 * (radiated + 0.5 * x->tube.holeSound()) + 2.0 * x->jet.turbulence();
        outRad[i] = static_cast<t_sample>(gramsci::phys::softLimit(static_cast<float>(sound) * g, 0.92f));
        outRefl[i] = static_cast<t_sample>(nearRefl * g);
    }

    for (int i = 0; !tube && i < n; ++i) {
        std::array<float, kMaxSegs> fOut{};
        std::array<float, kMaxSegs> bOut{};
        for (int s = 0; s < ns; ++s) {
            fOut[s] = x->segs[s].lossF.process(x->segs[s].fwd.read(x->segs[s].segDelay));
            bOut[s] = x->segs[s].lossB.process(x->segs[s].bwd.read(x->segs[s].segDelay));
        }

        const float farWave = fOut[ns - 1];
        const float farRefl = farWave * rEnd;
        const float radiated = x->radHP.processHP(farWave * (1.0f - std::fabs(rEnd) * 0.5f));

        const float nearRefl = bOut[0];
        float intoSeg0 = 0.0f;
        double hiss = 0.0;
        if (linked) {
            const gramsci::phys::wind::JetDrive::Shape shape{
                jl::read(in, n, jl::kJet, i), jl::read(in, n, jl::kOffset, i),
                jl::read(in, n, jl::kGain, i), jl::read(in, n, jl::kNoise, i)};
            const double back = -0.98 * x->mouth.process(nearRefl);
            intoSeg0 = static_cast<float>(x->jet.process(back, static_cast<double>(inPressMod[i]),
                                                         jl::read(in, n, jl::kBreath, i), period, shape));
            hiss = 2.0 * x->jet.turbulence();
        } else if (physLinked) {
            const float drive = std::clamp(static_cast<float>(plink::read(in, n, plink::kDrive, i)) + static_cast<float>(inPressMod[i]), 0.0f, 2.0f);
            const float p1 = static_cast<float>(plink::read(in, n, plink::kParam1, i));
            const float p2 = static_cast<float>(plink::read(in, n, plink::kParam2, i));
            const float p3 = static_cast<float>(plink::read(in, n, plink::kParam3, i));
            const float p4 = static_cast<float>(plink::read(in, n, plink::kParam4, i));
            const auto evalKind = [&](plink::SourceKind sk) -> float {
                switch (sk) {
                    case plink::SourceKind::Jet:
                        return x->wind.process(1, drive, nearRefl, fq, p1 > 0.0f ? p1 : 1.0f, p3, p4);
                    case plink::SourceKind::SingleReed:
                        return x->wind.process(2, drive, nearRefl, fq, p1 > 0.0f ? p1 : 1.0f, std::clamp(p3, 0.0f, 1.0f), p4);
                    case plink::SourceKind::DoubleReed:
                        return x->wind.process(3, drive, nearRefl, fq, p1 > 0.0f ? p1 : 1.0f, std::clamp(p3, 0.0f, 1.0f), p4);
                    case plink::SourceKind::FreeReed: {
                        const double bendFq = fq * std::pow(2.0, std::clamp(static_cast<double>(p2), -3.0, 3.0) / 12.0);
                        return x->wind.process(2, drive, nearRefl, bendFq, 1.0f + 0.08f * p1, 0.25f, p4);
                    }
                    case plink::SourceKind::Lip:
                        return x->wind.process(4, drive, nearRefl, fq, p1 > 0.0f ? p1 : 1.0f, std::clamp(p2, 0.0f, 1.0f), p4);
                    case plink::SourceKind::Vocal:
                        return x->wind.process(2, drive, nearRefl, fq, 0.7f + 0.8f * std::clamp(p1, 0.0f, 1.0f),
                                               std::clamp(1.0f - p2, 0.1f, 0.9f), p4);
                    default:
                        return 0.0f;
                }
            };
            const plink::SourceKind kA = plink::readKind(in, n, plink::kTypeA, i);
            const plink::SourceKind kB = plink::readKind(in, n, plink::kTypeB, i);
            const float xf = std::clamp(static_cast<float>(plink::read(in, n, plink::kXfade, i)), 0.0f, 1.0f);
            if (xf <= 0.001f || kA == kB) intoSeg0 = evalKind(kA);
            else if (xf >= 0.999f) intoSeg0 = evalKind(kB);
            else intoSeg0 = (1.0f - xf) * evalKind(kA) + xf * evalKind(kB);
        } else if (emode > 0) {
            const float p = std::clamp(baseP + static_cast<float>(inPressMod[i]), 0.0f, 2.0f);
            intoSeg0 = static_cast<float>(in[i]) + x->wind.process(emode, p, nearRefl, fq, emb, stf, nse);
        } else {
            intoSeg0 = static_cast<float>(in[i]) + nearRefl * rIn;
        }

        if (ns == 1) {
            x->segs[0].fwd.push(intoSeg0);
            x->segs[0].bwd.push(farRefl);
        } else {
            x->segs[0].fwd.push(intoSeg0);
            for (int s = 0; s < ns - 1; ++s) {
                float pPlusR = 0.0f, pMinusL = 0.0f;
                x->juncs[s].process(fOut[s], bOut[s + 1], pPlusR, pMinusL);
                x->segs[s].bwd.push(pMinusL);
                x->segs[s + 1].fwd.push(pPlusR);
            }
            x->segs[ns - 1].bwd.push(farRefl);
        }

        outRad[i] = static_cast<t_sample>(
            gramsci::phys::softLimit((radiated * (linked ? 0.7f : 1.0f) + static_cast<float>(hiss)) * g, 0.92f));
        outRefl[i] = static_cast<t_sample>(nearRefl * g);
    }

    return w + 7;
}

void bore_dsp(PhysBore* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        x->wind.init(sr);
        x->jet.init(sr);
        configureBore(x);
    }
    x->in_chans = std::max(1, sp[0]->s_nchans);
    signal_setmultiout(&sp[2], 1);
    signal_setmultiout(&sp[3], 1);
    dsp_add(bore_perform, 6, x, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[3]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysBore : public gramsci::phys::Box<GrPhysBore> {
public:
    static constexpr const char* kName = "gr.phys.res.bore~";
    static constexpr const char* kSummarySample = "  0000.0 Hz  doublereed";

    PhysBore s;

    static const char* excName(int m) {
        static const char* const names[] = {"external", "blow", "singlereed", "doublereed", "brass"};
        return names[std::clamp(m, 0, 4)];
    }

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.freq = 220.0;
        s.length_m = 0.0;
        s.diameter_mm = 15.0;
        s.celsius = 20.0;
        s.decay = 1.5;
        s.hf_damp = 0.35;
        s.end_refl = -0.92;
        s.in_refl = 0.92;
        s.gain = 0.7;
        s.n_segs = 1;
        s.auto_areas = false;
        s.exc_mode = 0;
        s.pressure = 0.55f;
        s.emb = 1.0f;
        s.stiff = 0.3f;
        s.noise = 1.0f;
        s.target_hole_shift = 1.0;
        s.smooth_hole_shift = 1.0;
        for (int i = 0; i < kMaxHoles; ++i) {
            s.holes[i].present = false;
            s.holes[i].pos = std::max(0.1, 0.88 - 0.07 * i);
            s.holes[i].open = 0.0;
            s.holes[i].size = 0.65;
            s.open_now[i] = 0.0;
        }
        for (auto& sg : s.segs) {
            sg.area = 1.0;
            sg.reset();
        }
        s.radHP.reset();
        s.wind.init(s.sr);
        s.in_chans = 1;
        s.linked = false;
        s.jet_cutoff = 1000.0;
        s.jet_mouth = 0.0;
        s.jet.init(s.sr);
        s.tube.allocate();
        s.tube_one_way = 100.0;
        parseCreation(
            [&](int k, const t_atom& a) {
                const double v = static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a)));
                if (k == 0 && v > 15.0) s.freq = v;
                else if (k == 1) s.end_refl = std::clamp(v, -0.995, 0.995);
                else if (k == 2) s.decay = std::clamp(v, 0.02, 20.0);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        configureBore(&s);
        boxSetup(p);
        portsInit(2);
        addSignalInlet();
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { bore_dsp(&s, sp); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 2 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            bore_freq_inlet2(&s, atom_getfloat(argv));
            repaint(gramsci::LAYER_MAIN);
        }
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        bool ok;
        if (key == "exc" && argc >= 1 && argv[0].a_type == A_FLOAT) {      // the panel sends the index
            t_atom a;
            SETSYMBOL(&a, gensym(excName(static_cast<int>(atom_getfloat(argv)))));
            ok = applyMessage(&s, key, 1, &a);
        } else {
            ok = applyMessage(&s, key, argc, argv);
        }
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Excitation");
        b.addCombo("Coupled excitation (external = the signal inlet)", "exc", s.exc_mode,
                   {"external", "blow", "singlereed", "doublereed", "brass"});
        b.addFloat("Breath pressure", "pressure", s.pressure, 0.0f, 2.0f);
        b.addFloat("Embouchure / jet", "emb", s.emb, 0.25f, 4.0f);
        b.addFloat("Reed / lip stiffness", "stiff", s.stiff, 0.0f, 1.0f);
        b.addFloat("Noise", "noise", s.noise, 0.0f, 2.0f);
        b.section("Bore");
        b.addFloat("Frequency (Hz)", "freq", static_cast<float>(s.freq), 20.0f, 2000.0f);
        b.addFloat("MIDI note", "note", static_cast<float>(69.0 + 12.0 * std::log2(std::max(20.0, s.freq) / 440.0)), 12.0f, 108.0f);
        b.addFloat("Decay (s)", "decay", static_cast<float>(s.decay), 0.02f, 20.0f);
        b.addFloat("High-frequency damping", "hf_damp", static_cast<float>(s.hf_damp), 0.0f, 1.5f);
        b.addFloat("Reflection at the open end", "refl", static_cast<float>(s.end_refl), -0.995f, 0.995f);
        b.addFloat("Reflection at the mouthpiece", "in_refl", static_cast<float>(s.in_refl), -0.995f, 0.995f);
        b.addFloat("Output gain", "gain", static_cast<float>(s.gain), 0.0f, 4.0f);
        b.section("Dimensions");
        b.addFloat("Length in metres (0 = use the frequency)", "length", static_cast<float>(s.length_m), 0.0f, 20.0f);
        b.addFloat("Inner diameter (mm)", "diameter", static_cast<float>(s.diameter_mm), 1.0f, 500.0f);
        b.addFloat("Air temperature (C)", "temp", static_cast<float>(s.celsius), -50.0f, 60.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  %.1f Hz  %s", s.freq, excName(s.exc_mode)); }
};

namespace {
void registerPhysBore() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysBore::registerClass("gr.phys.res.bore~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    GrPhysBore::registerAlias("gr.phys.bore~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2eres0x2ebore_tilde(void) { registerPhysBore(); }
extern "C" void setup_gr0x2ephys0x2eres0x2ebore0x7e(void) { registerPhysBore(); }
extern "C" void setup_gr0x2ephys0x2ebore_tilde(void) { registerPhysBore(); }
extern "C" void setup_gr0x2ephys0x2ebore0x7e(void) { registerPhysBore(); }
