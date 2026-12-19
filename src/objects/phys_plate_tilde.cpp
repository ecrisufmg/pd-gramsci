/**
 * @file phys_plate_tilde.cpp
 * @brief gr.phys.plate~ - 2D modal plate, membrane, and bowl resonator (no GUI)
 *
 * Models 2D vibrating surfaces with configurable geometry (@shape), material
 * presets (@material), aspect ratio (@aspect), stiffness (@stiff), damping
 * (@decay, @hf_damp), 2D strike/excitation coordinates (@pos x y), and
 * beating pairs (@beat_hz, @beat_mix).
 *
 * Inlet 0: audio excitation signal (from gr.phys.exc~, mallet~, pluck~, etc.) +
 *          messages: bang, strike [vel] [x] [y], shape <name>, material <name>,
 *          freq <Hz>, aspect <0.25..4>, stiff <0..1>, decay <sec>, hf_damp <0..3>,
 *          pos <x> [y], beat_hz <Hz>, beat_mix <0..1>, beat_pairs <0..6>,
 *          size <m>, thickness <mm>, tension <N/m>, gain <v>, clear
 * Inlet 1: float fundamental frequency in Hz
 * Outlet 0: audio output
 *
 * With size > 0 the fundamental comes from the dimensions: longest side (or diameter) in metres,
 * thickness, the density and stiffness of @material, and for membranes the tension. Rectangular
 * plates are simply supported, circular plates have a free edge. A freq message returns to Hz.
 */

#include "gr_material.h"
#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <new>
#include <string>

namespace {

constexpr int kModes = 12;
constexpr int kResonators = kModes * 2;
constexpr int kMaxInternalMallets = 2;
constexpr const char* kObj = "gr.phys.res.plate~";

enum class Shape2D {
    PlateRect = 0,
    PlateCirc = 1,
    MembraneCirc = 2,
    MembraneRect = 3,
    Bowl = 4,
    Bell = 5
};

constexpr std::array<double, kModes> kCircMembraneRatios = {
    1.0, 1.594, 2.136, 2.296, 2.653, 2.918, 3.156, 3.501, 3.600, 3.652, 4.060, 4.154
};

// free edge (Fletcher and Rossing, table 3.2)
constexpr std::array<double, kModes> kCircPlateRatios = {
    1.0, 1.73, 2.33, 3.91, 4.11, 6.30, 6.71, 7.34, 8.90, 10.07, 11.40, 11.90
};

// circular modes: nodal diameters and nodal circles of each entry above
constexpr std::array<int, kModes> kMembraneDiam = {0, 1, 2, 0, 3, 1, 4, 2, 0, 5, 3, 6};
constexpr std::array<double, kModes> kMembraneZero = {
    2.4048, 3.8317, 5.1356, 5.5201, 6.3802, 7.0156, 7.5883, 8.4172, 8.6537, 8.7715, 9.7610, 9.9361
};
constexpr std::array<int, kModes> kPlateDiam = {2, 0, 3, 1, 4, 5, 2, 0, 6, 3, 1, 7};
constexpr std::array<int, kModes> kPlateCircles = {0, 1, 0, 1, 0, 0, 1, 2, 0, 1, 2, 0};

double besselJ(int m, double x) {
    const double h = 0.5 * x;
    double term = 1.0;
    for (int i = 1; i <= m; ++i) term *= h / i;
    double sum = term;
    for (int k = 1; k < 40; ++k) {
        term *= -h * h / (k * (k + m));
        sum += term;
    }
    return sum;
}

// how much a strike at (x, y) of the square around the disc excites mode i, -1..1
double circularShape(bool membrane, int i, double x, double y) {
    const double dx = x - 0.5, dy = y - 0.5;
    const double r = std::min(0.99, 2.0 * std::sqrt(dx * dx + dy * dy));
    const double angle = std::atan2(dy, dx);
    if (membrane) {
        const int m = kMembraneDiam[i];
        // largest value of J_m, so that every mode reaches 1 somewhere
        static const double peak[] = {1.0, 0.5819, 0.4865, 0.4344, 0.3997, 0.3741, 0.3541};
        return besselJ(m, kMembraneZero[i] * r) / peak[m] * std::cos(m * angle);
    }
    // free plate: r^m, with a sign change at each nodal circle (positions from Fletcher and Rossing)
    const int m = kPlateDiam[i], n = kPlateCircles[i];
    double radial = m > 0 ? std::pow(r, m) : 1.0;
    if (n == 1) radial *= (1.0 - std::pow(r / (m == 0 ? 0.68 : 0.78), 2.0));
    if (n == 2) radial *= (1.0 - std::pow(r / 0.40, 2.0)) * (1.0 - std::pow(r / 0.84, 2.0));
    double top = 0.0;
    for (int k = 0; k <= 20; ++k) {
        const double q = k / 20.0;
        double v = m > 0 ? std::pow(q, m) : 1.0;
        if (n == 1) v *= (1.0 - std::pow(q / (m == 0 ? 0.68 : 0.78), 2.0));
        if (n == 2) v *= (1.0 - std::pow(q / 0.40, 2.0)) * (1.0 - std::pow(q / 0.84, 2.0));
        top = std::max(top, std::fabs(v));
    }
    return radial / std::max(0.05, top) * std::cos(m * angle);
}

constexpr std::array<double, kModes> kBowlRatios = {
    1.0, 2.0, 2.756, 3.98, 5.404, 6.82, 8.933, 10.6, 13.34, 15.8, 18.64, 21.5
};

// Carillon / church bell / metal campana modes: hum, prime, tierce, quint, nominal...
constexpr std::array<double, kModes> kBellRatios = {
    0.5, 1.0, 1.2, 1.5, 2.0, 2.5, 3.0, 4.0, 5.33, 6.70, 8.20, 9.80
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool parseShape(const std::string& s, Shape2D& out) {
    if (s == "plate_rect" || s == "plate" || s == "rect") { out = Shape2D::PlateRect; return true; }
    if (s == "plate_circ" || s == "circ_plate" || s == "cymbal") { out = Shape2D::PlateCirc; return true; }
    if (s == "membrane_circ" || s == "membrane" || s == "drum") { out = Shape2D::MembraneCirc; return true; }
    if (s == "membrane_rect" || s == "rect_membrane") { out = Shape2D::MembraneRect; return true; }
    if (s == "bowl" || s == "gong") { out = Shape2D::Bowl; return true; }
    if (s == "bell" || s == "campana") { out = Shape2D::Bell; return true; }
    return false;
}

struct PhysPlate {
    t_object* owner = nullptr;
    double sr;

    Shape2D shape;
    double freq;
    double aspect;
    double stiff;
    double decay;
    double hf_damp;
    double pos_x;
    double pos_y;
    double beat_hz;
    double beat_mix;
    int beat_pairs;
    double gain;
    double nl_glide;
    float env_energy;
    uint32_t seed;
    int material;          // index in gr_material.h
    double size_m;         // 0 = the fundamental is given in Hz
    double thickness_mm;
    double tension;

    std::array<double, kModes> spread{};
    std::array<double, kResonators> base_w{};
    std::array<gramsci::phys::ModalResonator, kResonators> res{};
    std::array<gramsci::phys::MalletVoice, kMaxInternalMallets> mallets{};
    int next_mallet;
    gramsci::phys::OnePole hpf;

};

void initSpread(PhysPlate* x) {
    gramsci::phys::Rng rng;
    rng.seed(x->seed);
    for (int i = 0; i < kModes; ++i) {
        x->spread[i] = static_cast<double>(rng.bipolar()) * 0.004;
    }
}

bool isMembrane(Shape2D s) { return s == Shape2D::MembraneCirc || s == Shape2D::MembraneRect; }

// fundamental from the dimensions, when a size was given
void physicalFreq(PhysPlate* x) {
    if (x->size_m <= 0.0 || x->shape == Shape2D::Bowl || x->shape == Shape2D::Bell) return;
    const auto& m = gramsci::phys::materials()[x->material];
    const double h = x->thickness_mm * 0.001;
    const double L = x->size_m, radius = 0.5 * L;
    const double asp = std::clamp(x->aspect, 0.25, 4.0);
    // rectangle: the second side is size / aspect
    const double side = std::sqrt((1.0 + asp * asp) / (L * L));
    double f = x->freq;
    switch (x->shape) {
        case Shape2D::PlateRect:
            f = 0.5 * gramsci::phys::kPi * gramsci::phys::plateKappa(h, m) * side * side;
            break;
        case Shape2D::PlateCirc:
            f = 0.836 * gramsci::phys::plateKappa(h, m) / (radius * radius);
            break;
        case Shape2D::MembraneRect:
            f = 0.5 * gramsci::phys::membraneSpeed(x->tension, h, m) * side;
            break;
        case Shape2D::MembraneCirc:
            f = 2.4048 * gramsci::phys::membraneSpeed(x->tension, h, m) / (gramsci::phys::kTwoPi * radius);
            break;
        default: break;
    }
    x->freq = std::clamp(f, 8.0, 12000.0);
}

void applyMaterial(PhysPlate* x, const std::string& mat) {
    const int index = gramsci::phys::materialIndex(mat.c_str());
    if (index >= 0) x->material = index;
    if (mat == "steel") {
        x->stiff = 0.65;
        x->decay = 4.5;
        x->hf_damp = 0.8;
    } else if (mat == "brass" || mat == "bronze") {
        x->stiff = 0.55;
        x->decay = 5.5;
        x->hf_damp = 0.9;
    } else if (mat == "aluminum") {
        x->stiff = 0.45;
        x->decay = 3.2;
        x->hf_damp = 1.1;
    } else if (mat == "glass") {
        x->stiff = 0.75;
        x->decay = 6.0;
        x->hf_damp = 0.55;
    } else if (mat == "wood") {
        x->stiff = 0.25;
        x->decay = 0.45;
        x->hf_damp = 1.8;
    } else if (mat == "skin") {
        x->stiff = 0.08;
        x->decay = 0.8;
        x->hf_damp = 1.5;
    } else {
        pd_error(x->owner, "%s: unknown material '%s'", kObj, mat.c_str());
    }
}

void configurePlate(PhysPlate* x) {
    if (x->sr <= 0.0) return;
    x->hpf.setLowpass(60.0, x->sr);
    physicalFreq(x);

    const double asp = std::clamp(x->aspect, 0.25, 4.0);
    const double baseDecay = std::max(0.02, x->decay);
    const double hf = std::max(0.0, x->hf_damp);
    const double stf = std::clamp(x->stiff, 0.0, 1.0);
    const double bm = std::clamp(x->beat_mix, 0.0, 1.0);
    const double gMain = std::cos(gramsci::phys::kPi * 0.5 * bm);
    const double gPair = std::sin(gramsci::phys::kPi * 0.5 * bm);

    // the twelve lowest (m, n) pairs of the rectangle, which depend on its proportions
    std::array<int, kModes> mGrid{}, nGrid{};
    std::array<double, kModes> best{};
    best.fill(1e18);
    for (int m = 1; m <= kModes; ++m) {
        for (int n = 1; n <= kModes; ++n) {
            const double v = m * m + (n * asp) * (n * asp);
            if (v >= best[kModes - 1]) continue;
            int k = kModes - 1;
            for (; k > 0 && best[k - 1] > v; --k) {
                best[k] = best[k - 1];
                mGrid[k] = mGrid[k - 1];
                nGrid[k] = nGrid[k - 1];
            }
            best[k] = v;
            mGrid[k] = m;
            nGrid[k] = n;
        }
    }
    const double rectNorm11 = (x->shape == Shape2D::PlateRect)
                                  ? (1.0 + asp * asp)
                                  : std::sqrt(1.0 + asp * asp);

    for (int i = 0; i < kModes; ++i) {
        double ratio = 1.0;
        const int m = mGrid[i];
        const int n = nGrid[i];

        switch (x->shape) {
            case Shape2D::PlateRect:
                ratio = (m * m + (n * asp) * (n * asp)) / rectNorm11;
                break;
            case Shape2D::MembraneRect:
                ratio = std::sqrt(m * m + (n * asp) * (n * asp)) / rectNorm11;
                break;
            case Shape2D::PlateCirc:
                ratio = kCircPlateRatios[i] * (1.0 + 0.016 * (stf - 0.5) * i);
                break;
            case Shape2D::MembraneCirc:
                ratio = kCircMembraneRatios[i] * (1.0 + 0.12 * stf * (kCircMembraneRatios[i] - 1.0));
                break;
            case Shape2D::Bowl:
                ratio = kBowlRatios[i] * (0.9 + 0.2 * stf);
                break;
            case Shape2D::Bell:
                ratio = kBellRatios[i] * (0.95 + 0.1 * stf);
                break;
        }

        const double fMode = x->freq * ratio * (1.0 + x->spread[i]);
        // the mode shape at the strike point: a mode struck on its nodal line stays silent
        double weight;
        if (x->shape == Shape2D::PlateCirc || x->shape == Shape2D::MembraneCirc) {
            weight = circularShape(x->shape == Shape2D::MembraneCirc, i, x->pos_x, x->pos_y);
        } else if (x->shape == Shape2D::Bowl || x->shape == Shape2D::Bell) {
            weight = std::max(0.12, std::fabs(std::sin(gramsci::phys::kPi * x->pos_x * m))) *
                     std::max(0.12, std::fabs(std::sin(gramsci::phys::kPi * x->pos_y * n)));
        } else {
            weight = std::sin(gramsci::phys::kPi * x->pos_x * m) * std::sin(gramsci::phys::kPi * x->pos_y * n);
        }
        const double amp = (1.0 / (1.0 + 0.22 * i)) * weight;
        const double modeDecay = baseDecay / std::pow(ratio, 0.35 * hf);

        const bool hasPair = (i < x->beat_pairs) && (x->beat_hz > 0.0);
        if (hasPair) {
            const double df = x->beat_hz * (1.0 + 0.45 * i);
            x->res[i * 2].configure(fMode, modeDecay, amp * gMain, x->sr);
            x->res[i * 2 + 1].configure(fMode + df, modeDecay * 0.98, amp * gPair, x->sr);
            x->base_w[i * 2] = gramsci::phys::kTwoPi * fMode / x->sr;
            x->base_w[i * 2 + 1] = gramsci::phys::kTwoPi * (fMode + df) / x->sr;
        } else {
            x->res[i * 2].configure(fMode, modeDecay, amp, x->sr);
            x->res[i * 2 + 1].active = false;
            x->base_w[i * 2] = gramsci::phys::kTwoPi * fMode / x->sr;
            x->base_w[i * 2 + 1] = 0.0;
        }
    }
}

void triggerPlateStrike(PhysPlate* x, float vel, double px, double py) {
    x->pos_x = std::clamp(px, 0.02, 0.98);
    x->pos_y = std::clamp(py, 0.02, 0.98);
    configurePlate(x);

    int idx = -1;
    for (int i = 0; i < kMaxInternalMallets; ++i) {
        if (!x->mallets[i].active) { idx = i; break; }
    }
    if (idx < 0) {
        idx = x->next_mallet;
        x->next_mallet = (x->next_mallet + 1) % kMaxInternalMallets;
    }
    x->mallets[idx].trigger(std::max(0.0f, vel), 1.3f, 1.0f, x->sr);
}

void plate_bang(PhysPlate* x) {
    triggerPlateStrike(x, 0.9f, x->pos_x, x->pos_y);
}

void plate_freq_inlet1(PhysPlate* x, t_floatarg f) {
    if (f > 10.0f) {
        x->freq = static_cast<double>(f);
        configurePlate(x);
    }
}

bool applyMessage(PhysPlate* x, const std::string& key, int argc, t_atom* argv) {
    if (key == "shape" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
        Shape2D s;
        if (parseShape(stripAt(atom_getsymbol(argv)->s_name), s)) {
            x->shape = s;
            configurePlate(x);
        }
    } else if (key == "material" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
        applyMaterial(x, stripAt(atom_getsymbol(argv)->s_name));
        configurePlate(x);
    } else if (key == "strike") {
        const float v = (argc >= 1) ? atom_getfloat(argv) : 0.9f;
        const double px = (argc >= 2) ? static_cast<double>(atom_getfloat(argv + 1)) : x->pos_x;
        const double py = (argc >= 3) ? static_cast<double>(atom_getfloat(argv + 2)) : x->pos_y;
        triggerPlateStrike(x, v, px, py);
    } else if (key == "freq" && argc >= 1) {
        x->size_m = 0.0;
        x->freq = std::max(15.0, static_cast<double>(atom_getfloat(argv)));
        configurePlate(x);
    } else if (key == "note" && argc >= 1) {
        x->size_m = 0.0;
        const double midi = static_cast<double>(atom_getfloat(argv));
        x->freq = std::max(15.0, 440.0 * std::pow(2.0, (midi - 69.0) / 12.0));
        configurePlate(x);
    } else if (key == "size" && argc >= 1) {
        const double v = static_cast<double>(atom_getfloat(argv));
        x->size_m = v <= 0.0 ? 0.0 : std::clamp(v, 0.02, 20.0);
        if (x->size_m > 0.0 && (x->shape == Shape2D::Bowl || x->shape == Shape2D::Bell))
            pd_error(x->owner, "%s: bowl and bell have no formula for their size; use freq", kObj);
        configurePlate(x);
    } else if (key == "thickness" && argc >= 1) {
        x->thickness_mm = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.01, 100.0);
        configurePlate(x);
    } else if (key == "tension" && argc >= 1) {
        x->tension = std::clamp(static_cast<double>(atom_getfloat(argv)), 10.0, 100000.0);
        configurePlate(x);
    } else if (key == "aspect" && argc >= 1) {
        x->aspect = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.25, 4.0);
        configurePlate(x);
    } else if (key == "stiff" && argc >= 1) {
        x->stiff = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
        configurePlate(x);
    } else if (key == "decay" && argc >= 1) {
        x->decay = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.02, 25.0);
        configurePlate(x);
    } else if (key == "hf_damp" && argc >= 1) {
        x->hf_damp = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 3.0);
        configurePlate(x);
    } else if (key == "pos" && argc >= 1) {
        x->pos_x = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.02, 0.98);
        if (argc >= 2) x->pos_y = std::clamp(static_cast<double>(atom_getfloat(argv + 1)), 0.02, 0.98);
        configurePlate(x);
    } else if (key == "beat_hz" && argc >= 1) {
        x->beat_hz = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 30.0);
        configurePlate(x);
    } else if (key == "beat_mix" && argc >= 1) {
        x->beat_mix = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
        configurePlate(x);
    } else if (key == "beat_pairs" && argc >= 1) {
        x->beat_pairs = std::clamp(static_cast<int>(atom_getfloat(argv)), 0, kModes);
        configurePlate(x);
    } else if ((key == "gain" || key == "amp") && argc >= 1) {
        x->gain = std::max(0.0, static_cast<double>(atom_getfloat(argv)));
    } else if (key == "nl" && argc >= 1) {
        x->nl_glide = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 1.0);
    } else if (key == "clear" || key == "panic") {
        for (auto& r : x->res) r.reset();
        for (auto& m : x->mallets) m.active = false;
        x->hpf.reset();
    } else {
        return false;
    }
    return true;
}

t_int* plate_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysPlate*>(w[1]);
    auto* in = reinterpret_cast<t_sample*>(w[2]);
    auto* out = reinterpret_cast<t_sample*>(w[3]);
    const int n = static_cast<int>(w[4]);
    const float g = static_cast<float>(x->gain);
    const float nl = static_cast<float>(x->nl_glide);
    const float envDecay = 0.9992f;
    float e = x->env_energy;

    // Non-compounding pitch-glide: shifts from base_w[r] proportional to instantaneous energy
    if (nl > 1e-4f) {
        const double glideFactor = 1.0 + static_cast<double>(nl * std::min(1.0f, e) * 0.18f);
        for (int r = 0; r < kResonators; ++r) {
            if (x->res[r].active && x->base_w[r] > 0.0) {
                const double wNew = std::min(gramsci::phys::kPi * 0.94, x->base_w[r] * glideFactor);
                x->res[r].a1 = 2.0 * std::sqrt(x->res[r].a2) * std::cos(wNew);
            }
        }
    }

    for (int i = 0; i < n; ++i) {
        float exc = static_cast<float>(in[i]);
        for (int m = 0; m < kMaxInternalMallets; ++m) {
            if (x->mallets[m].active) exc += x->mallets[m].nextSample();
        }
        exc = std::tanh(exc * 0.75f);
        float sum = 0.0f;
        for (int r = 0; r < kResonators; ++r) {
            sum += x->res[r].process(exc);
        }
        const float y = gramsci::phys::softLimit(x->hpf.processHP(sum) * g, 0.92f);
        const float ay = std::fabs(y);
        e = (ay > e) ? ay : gramsci::phys::flushDenormal(e * envDecay);
        out[i] = static_cast<t_sample>(y);
    }
    x->env_energy = e;
    return w + 5;
}

void plate_dsp(PhysPlate* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        configurePlate(x);
    }
    dsp_add(plate_perform, 4, x, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysPlate : public gramsci::phys::Box<GrPhysPlate> {
public:
    static constexpr const char* kName = "gr.phys.res.plate~";
    static constexpr const char* kSummarySample = "  membrane_circ  0000.0 Hz";

    PhysPlate s;

    static const char* shapeName(Shape2D sh) {
        switch (sh) {
            case Shape2D::PlateRect: return "plate_rect";
            case Shape2D::PlateCirc: return "plate_circ";
            case Shape2D::MembraneCirc: return "membrane_circ";
            case Shape2D::MembraneRect: return "membrane_rect";
            case Shape2D::Bowl: return "bowl";
            default: return "bell";
        }
    }

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.shape = Shape2D::PlateRect;
        s.freq = 180.0;
        s.material = 0;
        s.size_m = 0.0;
        s.thickness_mm = 1.0;
        s.tension = 3000.0;
        s.aspect = 1.35;
        s.stiff = 0.55;
        s.decay = 3.5;
        s.hf_damp = 0.9;
        s.pos_x = 0.27;
        s.pos_y = 0.33;
        s.beat_hz = 0.6;
        s.beat_mix = 0.5;
        s.beat_pairs = 4;
        s.gain = 0.035;
        s.nl_glide = 0.0;
        s.env_energy = 0.0f;
        s.seed = 77u;
        s.next_mallet = 0;
        initSpread(&s);
        for (auto& m : s.mallets) {
            m.init(s.sr, 0x77AA11u);
            m.active = false;
        }
        s.hpf.reset();
        parseCreation(
            [&](int k, const t_atom& a) {
                if (a.a_type == A_SYMBOL) {
                    Shape2D sh;
                    if (parseShape(stripAt(a.a_w.w_symbol->s_name), sh)) s.shape = sh;
                } else {
                    const double v = static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a)));
                    if (k == 0 && v > 15.0) s.freq = v;
                    else if (k == 1) s.decay = std::clamp(v, 0.02, 25.0);
                }
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        configurePlate(&s);
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { plate_dsp(&s, sp); }
    void onBang(int) { plate_bang(&s); }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            plate_freq_inlet1(&s, atom_getfloat(argv));
            repaint(gramsci::LAYER_MAIN);
        }
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        bool ok;
        if (key == "shape" && argc >= 1 && argv[0].a_type == A_FLOAT) {      // the panel sends the index
            t_atom a;
            SETSYMBOL(&a, gensym(shapeName(static_cast<Shape2D>(std::clamp(static_cast<int>(atom_getfloat(argv)), 0, 5)))));
            ok = applyMessage(&s, key, 1, &a);
        } else if ((key == "pos_x" || key == "pos_y") && argc >= 1 && argv[0].a_type == A_FLOAT) {
            const double v = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.02, 0.98);
            (key == "pos_x" ? s.pos_x : s.pos_y) = v;
            configurePlate(&s);
            ok = true;
        } else {
            ok = applyMessage(&s, key, argc, argv);
        }
        if (ok) repaint(gramsci::LAYER_MAIN);
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Plate");
        b.addCombo("Shape", "shape", static_cast<int>(s.shape),
                   {"plate_rect", "plate_circ", "membrane_circ", "membrane_rect", "bowl", "bell"});
        b.addFloat("Fundamental frequency (Hz)", "freq", static_cast<float>(s.freq), 15.0f, 2000.0f);
        b.addFloat("MIDI note", "note", static_cast<float>(69.0 + 12.0 * std::log2(std::max(15.0, s.freq) / 440.0)), 12.0f, 108.0f);
        b.addFloat("Size in metres (0 = use the frequency)", "size", static_cast<float>(s.size_m), 0.0f, 20.0f);
        b.addFloat("Thickness (mm, with a size)", "thickness", static_cast<float>(s.thickness_mm), 0.01f, 100.0f);
        b.addFloat("Membrane tension (N/m, with a size)", "tension", static_cast<float>(s.tension), 10.0f, 100000.0f);
        b.addFloat("Aspect ratio (rectangular shapes)", "aspect", static_cast<float>(s.aspect), 0.25f, 4.0f);
        b.addFloat("Stiffness", "stiff", static_cast<float>(s.stiff), 0.0f, 1.0f);
        b.addFloat("Decay (s)", "decay", static_cast<float>(s.decay), 0.02f, 25.0f);
        b.addFloat("High-frequency damping", "hf_damp", static_cast<float>(s.hf_damp), 0.0f, 3.0f);
        b.section("Strike point");
        b.addFloat("Position x", "pos_x", static_cast<float>(s.pos_x), 0.02f, 0.98f);
        b.addFloat("Position y", "pos_y", static_cast<float>(s.pos_y), 0.02f, 0.98f);
        b.section("Beating pairs");
        b.addFloat("Beat frequency (Hz)", "beat_hz", static_cast<float>(s.beat_hz), 0.0f, 30.0f);
        b.addFloat("Beat mix", "beat_mix", static_cast<float>(s.beat_mix), 0.0f, 1.0f);
        b.addInt("Beating modes", "beat_pairs", s.beat_pairs, 0, kModes);
        b.section("Output");
        b.addFloat("Gain", "gain", static_cast<float>(s.gain), 0.0f, 0.5f);
        b.addFloat("Pitch glide with energy", "nl", static_cast<float>(s.nl_glide), 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  %s  %.1f Hz", shapeName(s.shape), s.freq); }
};

namespace {
void registerPhysPlate() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysPlate::registerClass("gr.phys.res.plate~", true, CLASS_DEFAULT);
    GrPhysPlate::registerAlias("gr.phys.plate~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2eres0x2eplate_tilde(void) { registerPhysPlate(); }
extern "C" void setup_gr0x2ephys0x2eres0x2eplate0x7e(void) { registerPhysPlate(); }
extern "C" void setup_gr0x2ephys0x2eplate_tilde(void) { registerPhysPlate(); }
extern "C" void setup_gr0x2ephys0x2eplate0x7e(void) { registerPhysPlate(); }
