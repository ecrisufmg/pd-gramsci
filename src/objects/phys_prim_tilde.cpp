/**
 * @file phys_prim_tilde.cpp
 * @brief gr.phys.prim~ - unified mass / spring / damper primitive with TwoSlotXfade
 *
 * Inlet 0: input signal + messages (mode mass|spring|damper, mass, stiffness, nonlinearity, damping, xfade_ms, clear)
 * Inlet 1: float primary parameter (mass in mass, stiffness in spring, damping in damper)
 * Outlet 0: primitive output signal
 */

#include "gr_phys_box.h"
#include "gr_phys_link.h"
#include "gr_phys_modules.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>

namespace {

enum class PrimMode : int { Mass = 0, Spring = 1, Damper = 2 };

struct PrimSlot {
    PrimMode mode = PrimMode::Spring;
    gramsci::phys::MassPrimitive mass;
    gramsci::phys::SpringPrimitive spring;
    gramsci::phys::DamperPrimitive damper;

    void prepare(double sr) noexcept {
        mass.prepare(sr);
        spring.prepare(sr);
        damper.prepare(sr);
    }

    void reset() noexcept {
        mass.reset();
        spring.reset();
        damper.reset();
    }

    float process(float in) noexcept {
        switch (mode) {
            case PrimMode::Mass: return mass.process(in);
            case PrimMode::Spring: return spring.process(in);
            case PrimMode::Damper: return damper.process(in);
        }
        return 0.0f;
    }
};

class GrPhysPrim : public gramsci::phys::Box<GrPhysPrim> {
public:
    static constexpr const char* kName = "gr.phys.prim~";
    static constexpr const char* kSummarySample = "  damper  v 000.00";

    std::array<PrimSlot, 2> slots{};
    gramsci::phys::link::TwoSlotXfade xfade;
    double sr = 44100.0;
    float xfadeMs = 12.0f;

    float massVal = 0.01f;
    float stiffnessVal = 10.0f;
    float nonlinVal = 0.0f;
    float dampingVal = 0.5f;
    bool massOutVel = false;      // mass mode: output velocity (audible) instead of displacement

    void syncSlotParams(int idx) noexcept {
        auto& sl = slots[idx];
        sl.mass.mass = massVal;
        sl.mass.damping = dampingVal;
        sl.mass.outputVel = massOutVel;
        sl.spring.stiffness = stiffnessVal;
        sl.spring.nonlinearity = nonlinVal;
        sl.damper.damping = dampingVal;
    }

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        slots[0].prepare(sr);
        slots[1].prepare(sr);
        syncSlotParams(0);
        syncSlotParams(1);
        parseCreation(
            [&](int, const t_atom& a) {
                if (a.a_type == A_SYMBOL) {
                    const std::string m = atom_getsymbol(const_cast<t_atom*>(&a))->s_name;
                    if (m == "mass") slots[0].mode = PrimMode::Mass;
                    else if (m == "damper") slots[0].mode = PrimMode::Damper;
                    else slots[0].mode = PrimMode::Spring;
                }
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(1);
        addMessageInlet();
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysPrim*>(w[1]);
        auto* in = reinterpret_cast<const t_sample*>(w[2]);
        auto* out = reinterpret_cast<t_sample*>(w[3]);
        const int n = static_cast<int>(w[4]);
        for (int i = 0; i < n; ++i) {
            const float inp = static_cast<float>(in[i]);
            float g0 = 0.0f, g1 = 0.0f;
            x->xfade.nextGains(g0, g1);
            float y = 0.0f;
            if (x->xfade.runSlot0()) y += g0 * x->slots[0].process(inp);
            if (x->xfade.runSlot1()) y += g1 * x->slots[1].process(inp);
            out[i] = static_cast<t_sample>(y);
        }
        return w + 5;
    }

    void dspSetup(t_signal** sp) {
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            slots[0].prepare(sr);
            slots[1].prepare(sr);
            syncSlotParams(0);
            syncSlotParams(1);
        }
        dsp_add(&GrPhysPrim::performCallback, 4, this, sp[0]->s_vec, sp[1]->s_vec, sp[0]->s_n);
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id != 1 || argc < 1 || argv[0].a_type != A_FLOAT) return;
        const PrimMode m = slots[xfade.current].mode;
        if (m == PrimMode::Mass) setParam("mass", argc, argv);
        else if (m == PrimMode::Damper) setParam("damping", argc, argv);
        else setParam("stiffness", argc, argv);
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;
        if (key == "mode" && argc >= 1) {
            PrimMode target = PrimMode::Spring;
            if (num) {
                const int idx = std::clamp(static_cast<int>(v), 0, 2);
                target = static_cast<PrimMode>(idx);
            } else {
                const std::string s = atom_getsymbol(argv)->s_name;
                if (s == "mass") target = PrimMode::Mass;
                else if (s == "damper") target = PrimMode::Damper;
                else if (s == "spring") target = PrimMode::Spring;
                else return false;
            }
            if (target != slots[xfade.current].mode) {
                const int nextSlot = 1 - xfade.current;
                slots[nextSlot].mode = target;
                slots[nextSlot].reset();
                syncSlotParams(nextSlot);
                xfade.triggerTo(nextSlot, static_cast<double>(xfadeMs), sr);
            }
        } else if (key == "mass" && num) {
            massVal = std::clamp(v, 1e-4f, 10.0f);
            syncSlotParams(0);
            syncSlotParams(1);
        } else if ((key == "stiffness" || key == "k") && num) {
            stiffnessVal = std::clamp(v, 0.0f, 1000.0f);
            syncSlotParams(0);
            syncSlotParams(1);
        } else if ((key == "nonlinearity" || key == "nl") && num) {
            nonlinVal = std::clamp(v, -10.0f, 10.0f);
            syncSlotParams(0);
            syncSlotParams(1);
        } else if ((key == "damping" || key == "c") && num) {
            dampingVal = std::clamp(v, 0.0f, 100.0f);
            syncSlotParams(0);
            syncSlotParams(1);
        } else if (key == "output" && argc >= 1) {
            if (num) massOutVel = (v >= 0.5f);
            else massOutVel = (std::string(atom_getsymbol(argv)->s_name) == "vel");
            syncSlotParams(0);
            syncSlotParams(1);
        } else if (key == "xfade_ms" && num) {
            xfadeMs = std::clamp(v, 0.5f, 200.0f);
        } else if (key == "clear") {
            slots[0].reset();
            slots[1].reset();
        } else {
            return false;
        }
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        const PrimMode m = slots[xfade.current].mode;
        b.section("Unified Primitive");
        b.addCombo("Mode", "mode", static_cast<int>(m), {"mass", "spring", "damper"});
        b.addFloat("Mass", "mass", massVal, 1e-4f, 10.0f);
        b.addFloat("Stiffness", "stiffness", stiffnessVal, 0.0f, 1000.0f);
        b.addFloat("Spring nonlinearity", "nonlinearity", nonlinVal, -10.0f, 10.0f);
        b.addFloat("Damping", "damping", dampingVal, 0.0f, 100.0f);
        b.addCombo("Mass output", "output", massOutVel ? 1 : 0, {"pos", "vel"});
        b.addFloat("Crossfade (ms)", "xfade_ms", xfadeMs, 0.5f, 200.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        const PrimMode m = slots[xfade.current].mode;
        const char* name = (m == PrimMode::Mass) ? "mass" : (m == PrimMode::Damper ? "damper" : "spring");
        const float val = (m == PrimMode::Mass) ? massVal : (m == PrimMode::Damper ? dampingVal : stiffnessVal);
        std::snprintf(o, n, "  %s  v %.2f", name, static_cast<double>(val));
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eprim_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysPrim::registerClass("gr.phys.prim~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eprim0x7e(void) { setup_gr0x2ephys0x2eprim_tilde(); }
