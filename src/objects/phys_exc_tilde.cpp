/**
 * @file phys_exc_tilde.cpp
 * @brief gr.phys.exc~ - unified open-loop physical exciter (no GUI)
 *
 * Modes (@mode): mallet | pluck | bow | blow | singlereed | doublereed
 * Generates excitation force/flow signals to drive any resonator (tube~, string~, bore~, body~).
 *
 * Inlet 0: audio passthrough (mallet/pluck) or velocity/pressure signal (bow/blow/reed) + messages:
 *          mode <name>, bang, float, strike <amp> [hardness], pluck <amp> [width] [bright],
 *          bow <vel> [pressure], blow <pressure> [bright], hardness <0..2>, width <ms>,
 *          bright <0..1>, vel <-2..2>, pressure <0..40>, blend <-1|0..1>, slope <v>,
 *          freq <Hz>, stiff <0..1>, amp <v>, noise <0..2>, smooth <ms>, stop, clear
 * Inlet 1: pressure / modulation signal (added to @pressure; 0 when unconnected)
 * Inlet 2: float primary parameter (hardness in mallet, bright in pluck/blow, pressure in bow/reed)
 * Outlet 0: excitation force/flow signal
 */

#include "gr_phys.h"
#include "gr_phys_box.h"
#include "gr_phys_link.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <new>
#include <string>

namespace {

constexpr int kMaxVoices = 8;
constexpr const char* kObj = "gr.phys.exc~";

enum class ExcMode {
    Mallet = 0,
    Pluck = 1,
    Bow = 2,
    Blow = 3,
    SingleReed = 4,
    DoubleReed = 5,
    Brass = 6,
    Rain = 7
};

std::string stripAt(const char* s) {
    if (!s) return "";
    if (s[0] == '@') ++s;
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool parseMode(const std::string& s, ExcMode& out) {
    if (s == "mallet") { out = ExcMode::Mallet; return true; }
    if (s == "pluck") { out = ExcMode::Pluck; return true; }
    if (s == "bow") { out = ExcMode::Bow; return true; }
    if (s == "blow" || s == "jet") { out = ExcMode::Blow; return true; }
    if (s == "singlereed" || s == "reed") { out = ExcMode::SingleReed; return true; }
    if (s == "doublereed") { out = ExcMode::DoubleReed; return true; }
    if (s == "brass" || s == "lip") { out = ExcMode::Brass; return true; }
    if (s == "rain" || s == "particles" || s == "beads") { out = ExcMode::Rain; return true; }
    return false;
}

struct ExcSlot {
    std::array<gramsci::phys::MalletVoice, kMaxVoices> mallets;
    std::array<gramsci::phys::PluckVoice, kMaxVoices> plucks;
    gramsci::phys::BowExciter bow;
    gramsci::phys::BlowExciter blow;
    gramsci::phys::ReedExciter reed;
    gramsci::phys::LipExciter lip;
    gramsci::phys::RainExciter rain;
    int next_mallet = 0;
    int next_pluck = 0;

    void init(double sr, double smoothMs, uint32_t seedOffset) {
        next_mallet = 0;
        next_pluck = 0;
        for (int i = 0; i < kMaxVoices; ++i) {
            mallets[i].init(sr, 0x13579BDFu + seedOffset + static_cast<uint32_t>(i * 977));
            mallets[i].active = false;
            plucks[i].init(sr, 0x2468ACE1u + seedOffset + static_cast<uint32_t>(i * 733));
            plucks[i].active = false;
        }
        bow.init(sr, smoothMs, 0x51A7BEEFu + seedOffset);
        blow.init(sr, 0xB107E5u + seedOffset);
        reed.init(sr, 0x4EED51u + seedOffset);
        lip.init(sr, 0xB4A551u + seedOffset);
        rain.init(sr, 0x4A1701u + seedOffset);
    }

    void updateSr(double sr, double smoothMs) {
        for (auto& v : mallets) {
            if (v.active) v.init(sr, v.whiteRng.state);
        }
        for (auto& v : plucks) {
            if (v.active) v.init(sr, v.rng.state);
        }
        bow.init(sr, smoothMs);
        blow.init(sr);
        reed.init(sr);
        lip.init(sr);
        rain.init(sr);
    }

    void clear() {
        for (auto& v : mallets) v.active = false;
        for (auto& v : plucks) v.active = false;
    }
};

struct PhysExc {
    t_object* owner = nullptr;
    t_float f_in0;
    t_float in2_val;

    ExcMode mode;
    ExcMode prev_mode;
    std::array<ExcMode, 2> slot_mode;
    gramsci::phys::link::TwoSlotXfade xfade;
    double xfade_ms;
    double sr;

    // Shared / mode parameters
    t_float amp;
    t_float hardness;
    t_float vel_hard;
    t_float width_ms;
    t_float bright;
    t_float pressure;
    t_float slope;
    t_float noise;
    t_float smooth_ms;
    t_float blend;
    t_float freq;
    t_float stiff;
    t_float emb;
    t_float rain_rate;
    t_float rain_bounce;
    bool passthrough;

    std::array<ExcSlot, 2> slots;
};

void setExcMode(PhysExc* x, ExcMode newMode) {
    if (newMode == x->mode) return;
    x->prev_mode = x->mode;
    x->mode = newMode;
    const int targetSlot = (x->xfade.current == 0) ? 1 : 0;
    x->slot_mode[targetSlot] = newMode;
    x->slot_mode[1 - targetSlot] = x->prev_mode;
    x->xfade.triggerTo(targetSlot, x->xfade_ms, x->sr);
}

void triggerMallet(PhysExc* x, float vel, float hard) {
    const float v = std::max(0.0f, vel);
    if (v <= 0.0f) return;
    const float h = std::clamp(hard + (v - 0.5f) * static_cast<float>(x->vel_hard), 0.0f, 2.0f);
    ExcSlot& sl = x->slots[x->xfade.current];
    int idx = -1;
    for (int i = 0; i < kMaxVoices; ++i) {
        if (!sl.mallets[i].active) { idx = i; break; }
    }
    if (idx < 0) {
        idx = sl.next_mallet;
        sl.next_mallet = (sl.next_mallet + 1) % kMaxVoices;
    }
    sl.mallets[idx].trigger(v, h, static_cast<float>(x->noise), x->sr);
}

void triggerPluck(PhysExc* x, float vel, float widthMs, float bright) {
    const float v = std::max(0.0f, vel);
    if (v <= 0.0f) return;
    ExcSlot& sl = x->slots[x->xfade.current];
    int idx = -1;
    for (int i = 0; i < kMaxVoices; ++i) {
        if (!sl.plucks[i].active) { idx = i; break; }
    }
    if (idx < 0) {
        idx = sl.next_pluck;
        sl.next_pluck = (sl.next_pluck + 1) % kMaxVoices;
    }
    sl.plucks[idx].trigger(v, widthMs, bright, x->sr);
}

void exc_inlet2(PhysExc* x, t_floatarg f) {
    switch (x->mode) {
        case ExcMode::Mallet:
            x->hardness = std::clamp(static_cast<float>(f), 0.0f, 2.0f);
            break;
        case ExcMode::Pluck:
        case ExcMode::Blow:
            x->bright = std::clamp(static_cast<float>(f), 0.0f, 1.0f);
            break;
        case ExcMode::Bow:
        case ExcMode::SingleReed:
        case ExcMode::DoubleReed:
        case ExcMode::Brass:
            x->pressure = std::clamp(static_cast<float>(f), 0.0f, 40.0f);
            break;
        case ExcMode::Rain:
            x->rain_rate = std::clamp(static_cast<float>(f), 0.0f, 300.0f);
            break;
    }
}

void exc_bang(PhysExc* x) {
    if (x->mode == ExcMode::Pluck) {
        triggerPluck(x, x->amp, x->width_ms, x->bright);
    } else {
        triggerMallet(x, x->amp, x->hardness);
    }
}

void exc_float(PhysExc* x, t_floatarg f) {
    const float v = static_cast<float>(f);
    if (x->mode == ExcMode::Mallet) {
        if (v > 0.0f) triggerMallet(x, v * x->amp, x->hardness);
    } else if (x->mode == ExcMode::Pluck) {
        if (v > 0.0f) triggerPluck(x, v * x->amp, x->width_ms, x->bright);
    } else if (x->mode == ExcMode::Bow) {
        x->f_in0 = std::clamp(v, -2.0f, 2.0f);
    } else if (x->mode == ExcMode::Rain) {
        x->rain_rate = std::clamp(v, 0.0f, 300.0f);
    } else {
        x->f_in0 = std::clamp(v, 0.0f, 2.0f);
        x->pressure = std::clamp(v, 0.0f, 2.0f);
    }
}

bool applyMessage(PhysExc* x, const std::string& key, int argc, t_atom* argv) {
    ExcMode parsedMode;
    if (parseMode(key, parsedMode)) {
        setExcMode(x, parsedMode);
        return true;
    }

    if (key == "mode" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
        const std::string m = stripAt(atom_getsymbol(argv)->s_name);
        if (m == "rosin") {
            setExcMode(x, ExcMode::Bow);
            x->blend = 0.0f;
        } else if (m == "creak") {
            setExcMode(x, ExcMode::Bow);
            x->blend = 1.0f;
        } else if (m == "auto") {
            x->blend = -1.0f;
        } else if (parseMode(m, parsedMode)) {
            setExcMode(x, parsedMode);
        } else {
            pd_error(x->owner, "%s: unknown mode '%s'", kObj, m.c_str());
        }
    } else if (key == "xfade" && argc >= 1) {
        x->xfade_ms = std::clamp(static_cast<double>(atom_getfloat(argv)), 0.0, 2000.0);
    } else if (key == "strike") {
        setExcMode(x, ExcMode::Mallet);
        const float v = (argc >= 1) ? atom_getfloat(argv) * x->amp : x->amp;
        const float h = (argc >= 2) ? atom_getfloat(argv + 1) : x->hardness;
        triggerMallet(x, v, h);
    } else if (key == "pluck") {
        setExcMode(x, ExcMode::Pluck);
        const float v = (argc >= 1) ? atom_getfloat(argv) * x->amp : x->amp;
        const float w = (argc >= 2) ? atom_getfloat(argv + 1) : x->width_ms;
        const float b = (argc >= 3) ? atom_getfloat(argv + 2) : x->bright;
        triggerPluck(x, v, w, b);
    } else if (key == "bow") {
        setExcMode(x, ExcMode::Bow);
        if (argc >= 1) x->f_in0 = std::clamp(atom_getfloat(argv), -2.0f, 2.0f);
        if (argc >= 2) x->pressure = std::clamp(atom_getfloat(argv + 1), 0.0f, 40.0f);
    } else if (key == "blow") {
        setExcMode(x, ExcMode::Blow);
        if (argc >= 1) {
            const float p = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
            x->f_in0 = p;
            x->pressure = p;
        }
        if (argc >= 2) x->bright = std::clamp(atom_getfloat(argv + 1), 0.0f, 1.0f);
    } else if ((key == "hardness" || key == "mallet") && argc >= 1) {
        x->hardness = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if (key == "vel_hard" && argc >= 1) {
        x->vel_hard = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if (key == "width" && argc >= 1) {
        x->width_ms = std::clamp(atom_getfloat(argv), 0.4f, 30.0f);
    } else if ((key == "bright" || key == "tone") && argc >= 1) {
        x->bright = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "vel" && argc >= 1) {
        x->f_in0 = std::clamp(atom_getfloat(argv), -2.0f, 2.0f);
    } else if ((key == "pressure" || key == "force") && argc >= 1) {
        x->pressure = std::clamp(atom_getfloat(argv), 0.0f, 40.0f);
    } else if ((key == "slope" || key == "rosin") && argc >= 1) {
        x->slope = std::clamp(atom_getfloat(argv), 0.5f, 20.0f);
    } else if (key == "blend" && argc >= 1) {
        x->blend = std::clamp(atom_getfloat(argv), -1.0f, 1.0f);
    } else if (key == "smooth" && argc >= 1) {
        x->smooth_ms = std::clamp(atom_getfloat(argv), 1.0f, 250.0f);
        x->slots[0].bow.setSmoothMs(static_cast<double>(x->smooth_ms));
        x->slots[1].bow.setSmoothMs(static_cast<double>(x->smooth_ms));
    } else if (key == "freq" && argc >= 1) {
        x->freq = std::clamp(atom_getfloat(argv), 20.0f, 2000.0f);
    } else if (key == "note" && argc >= 1) {
        const double hz = 440.0 * std::pow(2.0, (static_cast<double>(atom_getfloat(argv)) - 69.0) / 12.0);
        x->freq = std::clamp(static_cast<float>(hz), 20.0f, 2000.0f);
    } else if ((key == "emb" || key == "embouchure" || key == "jet") && argc >= 1) {
        x->emb = std::clamp(atom_getfloat(argv), 0.25f, 4.0f);
    } else if (key == "stiff" && argc >= 1) {
        x->stiff = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "amp" && argc >= 1) {
        x->amp = std::max(0.0f, atom_getfloat(argv));
    } else if (key == "noise" && argc >= 1) {
        x->noise = std::clamp(atom_getfloat(argv), 0.0f, 2.0f);
    } else if (key == "rate" && argc >= 1) {
        x->rain_rate = std::clamp(atom_getfloat(argv), 0.0f, 300.0f);
    } else if ((key == "bounce" || key == "scatter") && argc >= 1) {
        x->rain_bounce = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
    } else if (key == "passthrough" && argc >= 1) {
        x->passthrough = (atom_getfloat(argv) != 0.0f);
    } else if (key == "stop") {
        x->f_in0 = 0.0f;
        if (x->mode == ExcMode::Blow || x->mode == ExcMode::SingleReed || x->mode == ExcMode::DoubleReed) {
            x->pressure = 0.0f;
        }
    } else if (key == "clear") {
        x->slots[0].clear();
        x->slots[1].clear();
        x->f_in0 = 0.0f;
    } else {
        return false;
    }
    return true;
}

float processSlot(ExcSlot& sl, ExcMode m, const PhysExc* x, float s0, float sm) {
    const float baseP = static_cast<float>(x->pressure);
    const float slope = static_cast<float>(x->slope);
    const float nse = static_cast<float>(x->noise);
    const float bl = static_cast<float>(x->blend);
    const float br = static_cast<float>(x->bright);
    const float fq = static_cast<float>(x->freq);
    const float st = static_cast<float>(x->stiff);
    const float em = static_cast<float>(x->emb);
    const float rr = static_cast<float>(x->rain_rate);
    const float rb = static_cast<float>(x->rain_bounce);
    const float hd = static_cast<float>(x->hardness);
    const float g = static_cast<float>(x->amp);
    const bool pt = x->passthrough;

    if (m == ExcMode::Mallet) {
        float y = pt ? s0 : 0.0f;
        for (auto& v : sl.mallets) {
            if (v.active) y += v.nextSample();
        }
        return y;
    }
    if (m == ExcMode::Pluck) {
        float y = pt ? s0 : 0.0f;
        for (auto& v : sl.plucks) {
            if (v.active) y += v.nextSample();
        }
        return y;
    }
    if (m == ExcMode::Bow) {
        const float pBow = std::clamp(baseP + sm, 0.0f, 40.0f);
        return sl.bow.process(s0, pBow, 0.0f, slope, nse, bl) * g;
    }
    if (m == ExcMode::Blow) {
        const float pBlow = std::clamp((std::fabs(s0) > 1e-5f ? s0 : baseP) + sm, 0.0f, 2.0f);
        return sl.blow.process(pBlow, fq, em, br, nse) * g;
    }
    if (m == ExcMode::Brass) {
        const float pLip = std::clamp((std::fabs(s0) > 1e-5f ? s0 : baseP) + sm, 0.0f, 2.0f);
        return sl.lip.process(pLip, fq, em, br, nse) * g;
    }
    if (m == ExcMode::Rain) {
        const float rEff = std::clamp(rr + std::fabs(s0) * 60.0f + sm * 40.0f, 0.0f, 300.0f);
        return sl.rain.process(rEff, hd, rb, nse) * g;
    }
    const float pReed = std::clamp((std::fabs(s0) > 1e-5f ? s0 : baseP) + sm, 0.0f, 2.0f);
    const bool dbl = (m == ExcMode::DoubleReed);
    return sl.reed.process(pReed, fq, br, st, nse, dbl) * g;
}

t_int* exc_perform(t_int* w) {
    auto* x = reinterpret_cast<PhysExc*>(w[1]);
    auto* in0 = reinterpret_cast<t_sample*>(w[2]);
    auto* inMod = reinterpret_cast<t_sample*>(w[3]);
    auto* out = reinterpret_cast<t_sample*>(w[4]);
    const int n = static_cast<int>(w[5]);

    for (int i = 0; i < n; ++i) {
        const float s0 = static_cast<float>(in0[i]);
        const float sm = static_cast<float>(inMod[i]);
        const bool run0 = x->xfade.runSlot0();
        const bool run1 = x->xfade.runSlot1();
        float g0 = 0.0f, g1 = 0.0f;
        x->xfade.nextGains(g0, g1);

        float y = 0.0f;
        if (run0) y += g0 * processSlot(x->slots[0], x->slot_mode[0], x, s0, sm);
        if (run1) y += g1 * processSlot(x->slots[1], x->slot_mode[1], x, s0, sm);
        out[i] = static_cast<t_sample>(y);
    }

    return w + 6;
}

void exc_dsp(PhysExc* x, t_signal** sp) {
    const double sr = static_cast<double>(sp[0]->s_sr);
    if (sr > 0.0 && sr != x->sr) {
        x->sr = sr;
        x->slots[0].updateSr(sr, static_cast<double>(x->smooth_ms));
        x->slots[1].updateSr(sr, static_cast<double>(x->smooth_ms));
    }
    dsp_add(exc_perform, 5, x, sp[0]->s_vec, sp[1]->s_vec, sp[2]->s_vec, sp[0]->s_n);
}

}  // namespace

class GrPhysExc : public gramsci::phys::Box<GrPhysExc> {
public:
    static constexpr const char* kName = "gr.phys.exc~";
    static constexpr const char* kSummarySample = "  singlereed  amp 0.00";

    PhysExc s;

    static const char* modeName(ExcMode m) {
        static const char* const names[] = {"mallet", "pluck", "bow", "blow", "singlereed", "doublereed", "brass", "rain"};
        return names[std::clamp(static_cast<int>(m), 0, 7)];
    }

    void setup(const gramsci::ArgParser& p) {
        s.owner = &hdr.pd;
        s.f_in0 = 0.0f;
        s.in2_val = 0.0f;
        s.mode = ExcMode::Mallet;
        s.prev_mode = ExcMode::Mallet;
        s.slot_mode = {{ExcMode::Mallet, ExcMode::Mallet}};
        s.xfade = gramsci::phys::link::TwoSlotXfade{};
        s.xfade_ms = 20.0;
        s.sr = static_cast<double>(sys_getsr() > 0 ? sys_getsr() : 44100.0f);
        s.amp = 1.0f;
        s.hardness = 1.5f;
        s.vel_hard = 0.0f;
        s.width_ms = 4.0f;
        s.bright = 0.6f;
        s.pressure = 0.5f;
        s.slope = 5.0f;
        s.noise = 1.0f;
        s.smooth_ms = 25.0f;
        s.blend = -1.0f;
        s.freq = 220.0f;
        s.stiff = 0.3f;
        s.emb = 1.0f;
        s.rain_rate = 25.0f;
        s.rain_bounce = 0.6f;
        s.passthrough = false;
        s.slots[0].init(s.sr, static_cast<double>(s.smooth_ms), 0u);
        s.slots[1].init(s.sr, static_cast<double>(s.smooth_ms), 0x10101u);
        parseCreation(
            [&](int, const t_atom& a) {
                if (a.a_type != A_SYMBOL) return;
                ExcMode m;
                if (parseMode(stripAt(a.a_w.w_symbol->s_name), m)) s.mode = m;
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        s.prev_mode = s.mode;
        s.slot_mode = {{s.mode, s.mode}};
        s.xfade = gramsci::phys::link::TwoSlotXfade{};
        setSignalScalar(s.f_in0);
        boxSetup(p);
        portsInit(1);
        addSignalInlet();
        addMessageInlet();
    }

    void dspSetup(t_signal** sp) { exc_dsp(&s, sp); }

    void onBang(int) { exc_bang(&s); }

    void onFloat(int, float f) {
        exc_float(&s, f);
        setSignalScalar(s.f_in0);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == 2 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            exc_inlet2(&s, atom_getfloat(argv));
            repaint(gramsci::LAYER_MAIN);
        }
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        bool ok;
        if (key == "mode" && argc >= 1 && argv[0].a_type == A_FLOAT) {      // the panel sends the index
            t_atom a;
            SETSYMBOL(&a, gensym(modeName(static_cast<ExcMode>(std::clamp(static_cast<int>(atom_getfloat(argv)), 0, 7)))));
            ok = applyMessage(&s, key, 1, &a);
        } else {
            ok = applyMessage(&s, key, argc, argv);
        }
        if (ok) {
            setSignalScalar(s.f_in0);
            repaint(gramsci::LAYER_MAIN);
        }
        return ok;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Exciter");
        b.addCombo("Mode", "mode", static_cast<int>(s.mode),
                   {"mallet", "pluck", "bow", "blow", "singlereed", "doublereed", "brass", "rain"});
        b.addFloat("Amplitude", "amp", s.amp, 0.0f, 4.0f);
        b.addFloat("Mode crossfade (ms)", "xfade", static_cast<float>(s.xfade_ms), 0.0f, 2000.0f);
        b.addBool("Pass the input signal through", "passthrough", s.passthrough);
        b.section("Mallet");
        b.addFloat("Hardness (0 felt, 1 wood, 2 metal)", "hardness", s.hardness, 0.0f, 2.0f);
        b.addFloat("Velocity to hardness", "vel_hard", s.vel_hard, 0.0f, 2.0f);
        b.section("Pluck");
        b.addFloat("Pluck width (ms)", "width", s.width_ms, 0.4f, 30.0f);
        b.addFloat("Brightness", "bright", s.bright, 0.0f, 1.0f);
        b.section("Bow, breath and lips");
        b.addFloat("Pressure", "pressure", s.pressure, 0.0f, 40.0f);
        b.addFloat("Rosin slope", "slope", s.slope, 0.5f, 20.0f);
        b.addFloat("Noise", "noise", s.noise, 0.0f, 2.0f);
        b.addFloat("Velocity smoothing (ms)", "smooth", s.smooth_ms, 1.0f, 250.0f);
        b.addFloat("Blend (-1 auto, 0 rosin, 1 creak)", "blend", s.blend, -1.0f, 1.0f);
        b.addFloat("Frequency of the lips / reed (Hz)", "freq", s.freq, 20.0f, 2000.0f);
        b.addFloat("Reed / lip stiffness", "stiff", s.stiff, 0.0f, 1.0f);
        b.addFloat("Embouchure / jet", "emb", s.emb, 0.25f, 4.0f);
        b.section("Rain");
        b.addFloat("Rate (events per second)", "rate", s.rain_rate, 0.0f, 300.0f);
        b.addFloat("Bounce / scatter", "bounce", s.rain_bounce, 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const { std::snprintf(o, n, "  %s  amp %.2f", modeName(s.mode), static_cast<double>(s.amp)); }
};

extern "C" void setup_gr0x2ephys0x2eexc_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysExc::registerClass("gr.phys.exc~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eexc0x7e(void) { setup_gr0x2ephys0x2eexc_tilde(); }
