/**
 * @file phys_tube_tilde.cpp
 * @brief gr.phys.tube~ - modal metal tube resonator for chimes and metallophones (no GUI)
 *
 * Models transverse bending modes of a free (or end-loaded) metal tube with
 * controllable beating pairs, strike position, high-frequency damping, and
 * optional multichannel (@mc N) array support.
 *
 * With length <m> (and diameter <mm>, wall <mm>, material <name>) the frequency follows from
 * the dimensions of a real tube with free ends.
 *
 * Inlet 0: audio excitation (mono or N-channel) + control messages:
 *          strike [ch] [vel] [pos] [hardness] [beat_mix], bang,
 *          freq <Hz>, freqs <f0 ...>, notes <m0 ...>, decay <sec>, hf_damp <v>,
 *          pos [ch] <0..1>, endload <0..1>, inharm <v>,
 *          beat_hz <Hz>, beat_slope <v>, beat_mix [ch] <0..1>, beat_pairs <0..6>,
 *          spread <v>, seed <n>, gain <v>, hpf <Hz>, limit <0|1>,
 *          energies, clear
 * Inlet 1: float frequency in Hz (updates tube 0, or all tubes if @mc == 1)
 * Outlet 0: audio signal (multichannel when @mc > 1)
 * Outlet 1: control telemetry (energies <e0 e1 ...>)
 */

#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {

constexpr int kMaxTubes = 64;
constexpr int kBaseModes = 6;
constexpr int kMaxResonators = kBaseModes * 2;
constexpr int kMaxInternalMallets = 2;
constexpr const char* kObj = "gr.phys.res.bar~";

constexpr std::array<double, kBaseModes> kFreeBarRatios = {
    1.0, 2.756, 5.404, 8.933, 13.344, 18.64
};

constexpr std::array<double, kBaseModes> kModeAmps = {
    1.0, 0.70, 0.52, 0.34, 0.24, 0.14
};

constexpr std::array<double, kBaseModes> kModeDecays = {
    1.0, 0.88, 0.68, 0.50, 0.32, 0.18
};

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

struct TubeVoice {
    double freq = 440.0;
    double pos = 0.25;
    double length = 0.0;      // m, 0 = the frequency is given in Hz
    double beat_mix = 0.5;
    float energy = 0.0f;
    int next_mallet = 0;

    std::array<double, kBaseModes> mode_spread{};
    std::array<double, kBaseModes> pair_spread{};
    std::array<gramsci::phys::ModalResonator, kMaxResonators> res{};
    std::array<gramsci::phys::MalletVoice, kMaxInternalMallets> mallets{};
    gramsci::phys::OnePole hpf;

    void initSpread(uint32_t seed) {
        gramsci::phys::Rng rng;
        rng.seed(seed);
        for (int m = 0; m < kBaseModes; ++m) {
            mode_spread[m] = static_cast<double>(rng.bipolar());
            pair_spread[m] = static_cast<double>(rng.range(0.85f, 1.15f));
        }
    }

    void resetAudio(double sr, double hpfHz) {
        for (auto& r : res) r.reset();
        for (auto& m : mallets) m.active = false;
        hpf.reset();
        hpf.setLowpass(hpfHz, sr);
        energy = 0.0f;
    }
};

struct PhysTube {
    t_object* owner = nullptr;
    t_float f_freq_in;

    int n_tubes;
    double sr;
    double decay;
    double hf_damp;
    double endload;
    double inharm;
    double beat_hz;
    double beat_slope;
    int beat_pairs;
    double spread;
    uint32_t seed;
    double gain;
    double hpf_hz;
    bool limit_on;
    double default_hardness;
    double diameter_mm = 38.0;
    double wall_mm = 1.5;
    int material = 1;         // aluminum

    std::vector<TubeVoice> tubes;
    std::vector<t_atom> energy_atoms;

    t_outlet* out_ctl;
};

void configureTube(PhysTube* x, int idx) {
    if (idx < 0 || idx >= static_cast<int>(x->tubes.size())) return;
    TubeVoice& tv = x->tubes[idx];
    const double sr = x->sr;
    if (sr <= 0.0) return;

    tv.hpf.setLowpass(x->hpf_hz, sr);

    const double baseDecay = std::max(0.01, x->decay);
    const double hf = std::max(0.0, x->hf_damp);
    const double el = std::clamp(x->endload, 0.0, 1.0);
    const double inh = std::clamp(x->inharm, 0.25, 2.0);
    const double bm = std::clamp(tv.beat_mix, 0.0, 1.0);
    const double gMainMix = std::cos(gramsci::phys::kPi * 0.5 * bm);
    const double gPairMix = std::sin(gramsci::phys::kPi * 0.5 * bm);

    for (int m = 0; m < kBaseModes; ++m) {
        // End-plug loading lowers lower bending modes more than higher modes
        const double loadScale = 1.0 - el * (0.42 / (1.0 + 0.85 * m));
        const double ratio = std::pow(kFreeBarRatios[m], inh) * loadScale;
        const double spreadMul = 1.0 + tv.mode_spread[m] * x->spread;
        const double fMode = tv.freq * ratio * spreadMul;

        // Position weighting along the tube length
        const double posWeight = std::max(0.15, std::fabs(std::sin(gramsci::phys::kPi * tv.pos * (m + 1))));

        // High-frequency damping and end-load damping of very high modes
        double modeDecay = baseDecay * std::pow(kModeDecays[m], hf);
        if (m >= 4 && el > 0.0) {
            modeDecay *= (1.0 - 0.35 * el);
        }

        const double modeGain = kModeAmps[m] * posWeight;
        const bool hasPair = (m < x->beat_pairs) && (x->beat_hz > 0.0);

        if (hasPair) {
            const double df = x->beat_hz * (1.0 + x->beat_slope * m) * tv.pair_spread[m];
            tv.res[m * 2].configure(fMode, modeDecay, modeGain * gMainMix, sr);
            tv.res[m * 2 + 1].configure(fMode + df, modeDecay * 0.98, modeGain * gPairMix, sr);
        } else {
            tv.res[m * 2].configure(fMode, modeDecay, modeGain, sr);
            tv.res[m * 2 + 1].active = false;
        }
    }
}

void configureAllTubes(PhysTube* x) {
    for (int i = 0; i < x->n_tubes; ++i) {
        configureTube(x, i);
    }
}

void triggerTubeMallet(PhysTube* x, int ch, float vel, double pos, float hard, double beatMix) {
    if (ch < 0 || ch >= x->n_tubes) return;
    TubeVoice& tv = x->tubes[ch];

    bool needReconfig = false;
    const double clampedPos = std::clamp(pos, 0.0, 1.0);
    const double clampedMix = std::clamp(beatMix, 0.0, 1.0);
    if (std::fabs(clampedPos - tv.pos) > 1e-6) {
        tv.pos = clampedPos;
        needReconfig = true;
    }
    if (std::fabs(clampedMix - tv.beat_mix) > 1e-6) {
        tv.beat_mix = clampedMix;
        needReconfig = true;
    }
    if (needReconfig) {
        configureTube(x, ch);
    }

    int idx = -1;
    for (int i = 0; i < kMaxInternalMallets; ++i) {
        if (!tv.mallets[i].active) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        idx = tv.next_mallet;
        tv.next_mallet = (tv.next_mallet + 1) % kMaxInternalMallets;
    }
    tv.mallets[idx].trigger(std::max(0.0f, vel), hard, 1.0f, x->sr);
}

void outputEnergies(PhysTube* x) {
    x->energy_atoms.resize(static_cast<size_t>(x->n_tubes));
    for (int i = 0; i < x->n_tubes; ++i) {
        SETFLOAT(&x->energy_atoms[i], static_cast<t_float>(x->tubes[i].energy));
    }
    outlet_anything(x->out_ctl, gensym("energies"), x->n_tubes, x->energy_atoms.data());
}

void tube_bang(PhysTube* x) {
    triggerTubeMallet(x, 0, 1.0f, x->tubes[0].pos, static_cast<float>(x->default_hardness), x->tubes[0].beat_mix);
}

// the frequency of every tube that was given a length
void applyDimensions(PhysTube* x) {
    const auto& m = gramsci::phys::materials()[x->material];
    for (auto& t : x->tubes)
        if (t.length > 0.0)
            t.freq = std::clamp(gramsci::phys::tubeFreq(t.length, x->diameter_mm * 0.001, x->wall_mm * 0.001, m),
                                8.0, 12000.0);
}

void tube_freq_inlet1(PhysTube* x, t_floatarg f) {
    if (f > 5.0f) {
        x->tubes[0].length = 0.0;
        x->tubes[0].freq = static_cast<double>(f);
        configureTube(x, 0);
    }
}

bool applyMessage(PhysTube* x, const std::string& key, int argc, t_atom* argv, bool allowInitOnly) {
    if (key == "mc" || key == "tubes") {
        if (allowInitOnly && argc >= 1) {
            x->n_tubes = std::clamp(static_cast<int>(atom_getfloat(argv)), 1, kMaxTubes);
        }
        return true;
    }

    if (key == "length" && argc >= 1) {
        const bool one = argc >= 2 && x->n_tubes > 1;
        const int ch = one ? static_cast<int>(atom_getfloat(argv)) : 0;
        const double L = static_cast<double>(atom_getfloat(argv + (one ? 1 : 0)));
        const double v = L <= 0.0 ? 0.0 : std::clamp(L, 0.02, 20.0);
        for (int i = 0; i < x->n_tubes; ++i)
            if (!one || i == ch) x->tubes[i].length = v;
        applyDimensions(x);
        configureAllTubes(x);
    } else if ((key == "diameter" || key == "wall") && argc >= 1) {
        const double v = static_cast<double>(atom_getfloat(argv));
        if (key == "diameter") x->diameter_mm = std::clamp(v, 1.0, 500.0);
        else x->wall_mm = std::clamp(v, 0.05, 250.0);
        applyDimensions(x);
        configureAllTubes(x);
    } else if (key == "material" && argc >= 1) {
        const int i = argv[0].a_type == A_FLOAT
                          ? std::clamp(static_cast<int>(atom_getfloat(argv)), 0,
                                       static_cast<int>(gramsci::phys::materials().size()) - 1)
                          : gramsci::phys::materialIndex(atom_getsymbol(argv)->s_name);
        if (i < 0) pd_error(x->owner, "%s: unknown material", kObj);
        else x->material = i;
        applyDimensions(x);
        configureAllTubes(x);
    } else if (key == "strike") {
        // strike [ch] [vel] [pos] [hardness] [beat_mix]
        const int ch = (argc >= 1) ? static_cast<int>(atom_getfloat(argv)) : 0;
        if (ch < 0 || ch >= x->n_tubes) return true;
        const float vel = (argc >= 2) ? atom_getfloat(argv + 1) : 1.0f;
        const double pos = (argc >= 3) ? static_cast<double>(atom_getfloat(argv + 2)) : x->tubes[ch].pos;
        const float hard = (argc >= 4) ? atom_getfloat(argv + 3) : static_cast<float>(x->default_hardness);
        const double mix = (argc >= 5) ? static_cast<double>(atom_getfloat(argv + 4)) : x->tubes[ch].beat_mix;
        triggerTubeMallet(x, ch, vel, pos, hard, mix);
    } else if ((key == "freq" || key == "note") && argc >= 1) {
        auto toHz = [&](double v) {
            return key == "note" ? 440.0 * std::pow(2.0, (v - 69.0) / 12.0) : v;
        };
        if (argc >= 2 && x->n_tubes > 1) {
            const int ch = static_cast<int>(atom_getfloat(argv));
            if (ch >= 0 && ch < x->n_tubes) x->tubes[ch].length = 0.0;
            const double f = toHz(static_cast<double>(atom_getfloat(argv + 1)));
            if (ch >= 0 && ch < x->n_tubes && f > 5.0) {
                x->tubes[ch].freq = f;
                configureTube(x, ch);
            }
        } else {
            const double f = toHz(static_cast<double>(atom_getfloat(argv)));
            if (f > 5.0) {
                for (auto& t : x->tubes) t.length = 0.0;
                for (int i = 0; i < x->n_tubes; ++i) x->tubes[i].freq = f;
                configureAllTubes(x);
            }
        }
    } else if (key == "freqs" && argc >= 1) {
        const int count = std::min(argc, x->n_tubes);
        for (int i = 0; i < count; ++i) x->tubes[i].length = 0.0;
        for (int i = 0; i < count; ++i) {
            const double f = static_cast<double>(atom_getfloat(argv + i));
            if (f > 5.0) x->tubes[i].freq = f;
        }
        configureAllTubes(x);
    } else if (key == "notes" && argc >= 1) {
        const int count = std::min(argc, x->n_tubes);
        for (int i = 0; i < count; ++i) x->tubes[i].length = 0.0;
        for (int i = 0; i < count; ++i) {
            x->tubes[i].freq = midiToHz(static_cast<double>(atom_getfloat(argv + i)));
        }
        configureAllTubes(x);
    } else if (key == "decay" && argc >= 1) {
        x->decay = std::max(0.01, static_cast<double>(atom_getfloat(argv)));
        configureAllTubes(x);
    } else if (key == "hf_damp" && argc >= 1) {
        x->hf_damp = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 4.0);
        configureAllTubes(x);
    } else if (key == "pos" && argc >= 1) {
        if (argc >= 2 && x->n_tubes > 1) {
            const int ch = static_cast<int>(atom_getfloat(argv));
            if (ch >= 0 && ch < x->n_tubes) {
                x->tubes[ch].pos = std::clamp(static_cast<double>(atom_getfloat(argv + 1)), 0.0, 1.0);
                configureTube(x, ch);
            }
        } else {
            const double p = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
            for (int i = 0; i < x->n_tubes; ++i) x->tubes[i].pos = p;
            configureAllTubes(x);
        }
    } else if (key == "endload" && argc >= 1) {
        x->endload = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
        configureAllTubes(x);
    } else if (key == "inharm" && argc >= 1) {
        x->inharm = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.25, 2.0);
        configureAllTubes(x);
    } else if (key == "beat_hz" && argc >= 1) {
        x->beat_hz = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 40.0);
        configureAllTubes(x);
    } else if (key == "beat_slope" && argc >= 1) {
        x->beat_slope = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 5.0);
        configureAllTubes(x);
    } else if (key == "beat_mix" && argc >= 1) {
        if (argc >= 2 && x->n_tubes > 1) {
            const int ch = static_cast<int>(atom_getfloat(argv));
            if (ch >= 0 && ch < x->n_tubes) {
                x->tubes[ch].beat_mix = std::clamp(static_cast<double>(atom_getfloat(argv + 1)), 0.0, 1.0);
                configureTube(x, ch);
            }
        } else {
            const double bm = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
            for (int i = 0; i < x->n_tubes; ++i) x->tubes[i].beat_mix = bm;
            configureAllTubes(x);
        }
    } else if (key == "beat_pairs" && argc >= 1) {
        x->beat_pairs = std::clamp(static_cast<int>(atom_getfloat(argv)), 0, kBaseModes);
        configureAllTubes(x);
    } else if (key == "spread" && argc >= 1) {
        x->spread = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 0.05);
        configureAllTubes(x);
    } else if (key == "seed" && argc >= 1) {
        x->seed = static_cast<uint32_t>(std::max(1, static_cast<int>(atom_getfloat(argv))));
        for (int i = 0; i < x->n_tubes; ++i) {
            x->tubes[i].initSpread(x->seed + static_cast<uint32_t>(i * 131));
        }
        configureAllTubes(x);
    } else if ((key == "gain" || key == "amp") && argc >= 1) {
        x->gain = std::max(0.0, static_cast<double>(atom_getfloat(argv)));
    } else if (key == "hpf" && argc >= 1) {
        x->hpf_hz = std::clamp(static_cast<double>(atom_getfloat(argv)), 10.0, 2000.0);
        configureAllTubes(x);
    } else if (key == "limit" && argc >= 1) {
        x->limit_on = (atom_getfloat(argv) != 0.0f);
    } else if ((key == "hardness" || key == "mallet") && argc >= 1) {
        x->default_hardness = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 2.0);
    } else if (key == "energies") {
        outputEnergies(x);
    } else if (key == "clear" || key == "panic") {
        for (int i = 0; i < x->n_tubes; ++i) {
            x->tubes[i].resetAudio(x->sr, x->hpf_hz);
        }
    } else {
        return false;
    }
    return true;
}

struct DspState {
    PhysTube* x;
    t_sample* in;
    t_sample* out;
    int n;
    int in_chans;
};

t_int* tube_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysTube*>(w[1]);
    auto* in = reinterpret_cast<t_sample*>(w[2]);
    auto* out = reinterpret_cast<t_sample*>(w[3]);
    const int n = static_cast<int>(w[4]);
    const int in_chans = static_cast<int>(w[5]);

    const float g = static_cast<float>(x->gain);
    const bool useLimit = x->limit_on;
    const float envDecay = std::exp(-1.0f / std::max(1.0f, static_cast<float>(x->sr * 0.04)));

    for (int ch = 0; ch < x->n_tubes; ++ch) {
        TubeVoice& tv = x->tubes[ch];
        const t_sample* inVec = in + ((in_chans > 1) ? (ch % in_chans) * n : 0);
        t_sample* outVec = out + ch * n;
        float e = tv.energy;

        for (int i = 0; i < n; ++i) {
            float exc = static_cast<float>(inVec[i]);
            for (int m = 0; m < kMaxInternalMallets; ++m) {
                if (tv.mallets[m].active) exc += tv.mallets[m].nextSample();
            }
            exc = std::tanh(exc * 0.85f);

            float modalSum = 0.0f;
            for (int r = 0; r < kMaxResonators; ++r) {
                modalSum += tv.res[r].process(exc);
            }

            float y = tv.hpf.processHP(modalSum) * g;
            if (useLimit) y = gramsci::phys::softLimit(y, 0.9f);

            const float ay = std::fabs(y);
            e = (ay > e) ? ay : gramsci::phys::flushDenormal(e * envDecay);

            outVec[i] = static_cast<t_sample>(y);
        }
        tv.energy = e;
    }

    return w + 6;
}

void tube_dsp(PhysTube* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    const int n = sp[0]->s_n;
    const int in_chans = std::max(1, sp[0]->s_nchans);

    signal_setmultiout(&sp[1], x->n_tubes);

    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        configureAllTubes(x);
    }

    dsp_add(tube_perform, 5, x, sp[0]->s_vec, sp[1]->s_vec, n, in_chans);
}

}  // namespace

class GrPhysTube : public gramsci::phys::Box<GrPhysTube> {
public:
    static constexpr const char* kName = "gr.phys.res.bar~";
    static constexpr const char* kSummarySample = "  64 tubes  0000.0 Hz  decay 00.0 s";

    PhysTube s;
    int tubes_wanted = 1;       // @mc: read when the object is created

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.f_freq_in = 440.0f;
        s.n_tubes = 1;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.decay = 4.0;
        s.hf_damp = 1.0;
        s.endload = 0.0;
        s.inharm = 1.0;
        s.beat_hz = 0.8;
        s.beat_slope = 1.5;
        s.beat_pairs = 3;
        s.spread = 0.002;
        s.seed = 1u;
        s.gain = 0.25;
        s.hpf_hz = 120.0;
        s.limit_on = true;
        s.default_hardness = 1.5;

        // the number of tubes decides the channels, so it is read first
        {
            auto& a = creationAtoms();
            for (size_t i = 0; i + 1 < a.size(); ++i) {
                if (a[i].a_type != A_SYMBOL || a[i].a_w.w_symbol->s_name[0] != '@') continue;
                const std::string key = stripAt(a[i].a_w.w_symbol->s_name);
                if ((key == "mc" || key == "tubes") && a[i + 1].a_type == A_FLOAT)
                    s.n_tubes = std::clamp(static_cast<int>(atom_getfloat(&a[i + 1])), 1, kMaxTubes);
            }
        }
        tubes_wanted = s.n_tubes;
        s.tubes.resize(static_cast<size_t>(s.n_tubes));
        for (int i = 0; i < s.n_tubes; ++i) {
            s.tubes[i].initSpread(s.seed + static_cast<uint32_t>(i * 131));
            s.tubes[i].resetAudio(s.sr, s.hpf_hz);
        }

        double initFreq = 440.0, initPos = 0.25;
        parseCreation(
            [&](int k, const t_atom& a) {
                const double v = static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a)));
                if (k == 0 && v > 5.0) initFreq = v;
                else if (k == 1) s.decay = std::max(0.01, v);
                else if (k == 2) initPos = std::clamp(v, 0.0, 1.0);
            },
            [](const std::string&, int, t_atom*) {});
        for (int t = 0; t < s.n_tubes; ++t) {
            s.tubes[t].freq = initFreq;
            s.tubes[t].pos = initPos;
        }
        parseCreation([](int, const t_atom&) {},
                      [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        configureAllTubes(&s);
        boxSetup(p);
        portsInit(1, 1);
        s.out_ctl = hdr.out[hdr.sigoutlets];
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { tube_dsp(&s, sp); }
    void onBang(int) { tube_bang(&s); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            tube_freq_inlet1(&s, atom_getfloat(argv));
            repaint(gramsci::LAYER_MAIN);
        }
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        if (key == "mc" || key == "tubes") {            // fixed when the object is created
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                tubes_wanted = std::clamp(static_cast<int>(atom_getfloat(argv)), 1, kMaxTubes);
                if (tubes_wanted != s.n_tubes && !restoringState())
                    post("%s: @mc %d takes effect when the object is created again (retype the box or reopen the patch)",
                         kName, tubes_wanted);
            }
            return true;
        }
        const bool ok = applyMessage(&s, key, argc, argv, false);
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Tubes");
        b.addInt("Number of tubes (channels; applies when the object is created again)", "mc", tubes_wanted, 1, kMaxTubes);
        b.addFloat("Frequency (Hz, all tubes)", "freq", static_cast<float>(s.tubes[0].freq), 5.0f, 4000.0f);
        b.addFloat("MIDI note (all tubes)", "note", static_cast<float>(69.0 + 12.0 * std::log2(std::max(5.0, s.tubes[0].freq) / 440.0)), 0.0f, 108.0f);
        b.addFloat("Strike position (all tubes)", "pos", static_cast<float>(s.tubes[0].pos), 0.0f, 1.0f);
        b.addFloat("Mallet hardness", "hardness", static_cast<float>(s.default_hardness), 0.0f, 2.0f);
        {
            std::vector<const char*> names;
            for (const auto& m : gramsci::phys::materials()) names.push_back(m.name);
            b.section("Dimensions");
            b.addFloat("Length in metres (all tubes, 0 = use the frequency)", "length",
                       static_cast<float>(s.tubes[0].length), 0.0f, 20.0f);
            b.addFloat("Outer diameter (mm)", "diameter", static_cast<float>(s.diameter_mm), 1.0f, 500.0f);
            b.addFloat("Wall thickness (mm)", "wall", static_cast<float>(s.wall_mm), 0.05f, 250.0f);
            b.addCombo("Material", "material", s.material, names);
        }
        b.section("Resonance");
        b.addFloat("Decay (s)", "decay", static_cast<float>(s.decay), 0.01f, 30.0f);
        b.addFloat("High-frequency damping", "hf_damp", static_cast<float>(s.hf_damp), 0.0f, 4.0f);
        b.addFloat("End load", "endload", static_cast<float>(s.endload), 0.0f, 1.0f);
        b.addFloat("Inharmonicity", "inharm", static_cast<float>(s.inharm), 0.25f, 2.0f);
        b.addFloat("Mode spread", "spread", static_cast<float>(s.spread), 0.0f, 0.05f);
        b.section("Beating pairs");
        b.addFloat("Beat frequency (Hz)", "beat_hz", static_cast<float>(s.beat_hz), 0.0f, 40.0f);
        b.addFloat("Beat slope", "beat_slope", static_cast<float>(s.beat_slope), 0.0f, 5.0f);
        b.addFloat("Beat mix (all tubes)", "beat_mix", static_cast<float>(s.tubes[0].beat_mix), 0.0f, 1.0f);
        b.addInt("Beating modes", "beat_pairs", s.beat_pairs, 0, kBaseModes);
        b.section("Output");
        b.addFloat("Gain", "gain", static_cast<float>(s.gain), 0.0f, 4.0f);
        b.addFloat("High-pass (Hz)", "hpf", static_cast<float>(s.hpf_hz), 10.0f, 2000.0f);
        b.addBool("Soft limiter", "limit", s.limit_on);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %d tube%s  %.1f Hz  decay %.1f s", s.n_tubes, s.n_tubes == 1 ? "" : "s", s.tubes[0].freq, s.decay);
    }
};

namespace {
void registerPhysBar() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysTube::registerClass("gr.phys.res.bar~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    GrPhysTube::registerAlias("gr.phys.tube~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2eres0x2ebar_tilde(void) { registerPhysBar(); }
extern "C" void setup_gr0x2ephys0x2eres0x2ebar0x7e(void) { registerPhysBar(); }
extern "C" void setup_gr0x2ephys0x2etube_tilde(void) { registerPhysBar(); }
extern "C" void setup_gr0x2ephys0x2etube0x7e(void) { registerPhysBar(); }
