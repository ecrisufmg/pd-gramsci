/**
 * @file phys_res_spring_tilde.cpp
 * @brief gr.phys.res.spring~ - Helical metal spring resonator & spring reverb tank
 *
 * Models a dispersive helical metal spring (allpass chirp dispersion chain +
 * longitudinal metallic ripple path + one-pole damping + magnetic coil
 * saturation) with both:
 *   1. Direct percussive/plucked excitation (bang, strike [vel], pluck [vel],
 *      or external audio exciters like gr.phys.exc.mallet~ / gr.phys.exc.pluck~).
 *   2. Continuous audio processing as a spring reverb tank (mono or multichannel,
 *      with per-channel tank spread and dry/wet mix).
 *
 * Inlet 0: audio signal (mono or multichannel) + messages
 * Inlet 1: float delay time (ms)
 * Outlet 0: spring audio signal (matches input channel count)
 */

#include "gramsci.hpp"
#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

constexpr int kMaxChans = 16;
constexpr int kAllpassStages = 24;
constexpr double kMaxDelayMs = 260.0;
constexpr double kTwoPi = 6.28318530717958647692;

struct SpringChannel {
    std::vector<double> buf;
    int write_pos = 0;
    std::array<double, kAllpassStages> ap_z{};
    double lp_state = 0.0;
    double dc_x1 = 0.0;
    double dc_y1 = 0.0;
    double hp_state = 0.0;

    // Internal percussive transient state
    double strike_env = 0.0;
    double strike_phase = 0.0;
    double strike_inc = 0.0;
    uint32_t rng = 0x13579BDFu;

    // Per-sample parameter smoothers (prevents clicks during live manipulation)
    double sm_delay_samps = 0.0;
    double sm_ap_a = 0.0;
    double sm_lp_g = 0.3;
    double sm_fb = 0.8;
    double sm_tens = 0.5;
    double sm_mix = 1.0;
    double sm_gain = 1.0;
    bool sm_init = false;

    void prepare(double sr) {
        const int cap = static_cast<int>(std::ceil(sr * (kMaxDelayMs * 0.001))) + 64;
        buf.assign(static_cast<size_t>(std::max(512, cap)), 0.0);
        reset();
    }

    void reset() {
        std::fill(buf.begin(), buf.end(), 0.0);
        ap_z.fill(0.0);
        write_pos = 0;
        lp_state = 0.0;
        dc_x1 = 0.0;
        dc_y1 = 0.0;
        hp_state = 0.0;
        strike_env = 0.0;
        strike_phase = 0.0;
        sm_init = false;
    }

    void triggerStrike(double vel, double sr, bool pluck_mode) {
        const double v = std::clamp(vel, 0.02, 2.0);
        strike_env = v * (pluck_mode ? 0.55 : 0.85);
        strike_phase = 0.0;
        // Short 1.8 ms (strike) or 3.5 ms (pluck) transient burst
        const double dur_s = pluck_mode ? 0.0035 : 0.0018;
        strike_inc = 1.0 / std::max(8.0, dur_s * sr);
    }

    double nextNoise() {
        rng = rng * 1664525u + 1013904223u;
        return (static_cast<double>(rng & 0xFFFFu) / 32768.0) - 1.0;
    }

    double readFrac(double delay_samples) const {
        const int sz = static_cast<int>(buf.size());
        const double d = std::clamp(delay_samples, 1.0, static_cast<double>(sz - 3));
        const int i0 = static_cast<int>(d);
        const double frac = d - static_cast<double>(i0);
        int idx0 = write_pos - i0;
        if (idx0 < 0) idx0 += sz;
        int idx1 = idx0 - 1;
        if (idx1 < 0) idx1 += sz;
        return buf[idx0] * (1.0 - frac) + buf[idx1] * frac;
    }
};

class GrPhysResSpring : public gramsci::phys::Box<GrPhysResSpring> {
public:
    static constexpr const char* kName = "gr.phys.res.spring~";
    static constexpr const char* kSummarySample = "  000 ms  T60 00.0 s  disp 0.00";

    double delay_ms = 38.0;
    double decay_s = 2.4;
    double dispersion = 0.78;
    double cutoff_hz = 2800.0;
    double damp = 0.32;
    double tension = 0.50;
    double drive = 0.12;
    double mix = 1.0;
    double gain = 1.0;
    double spread = 0.15;

    // Physical spring geometry
    double length_m = 0.35;
    double turns = 120.0;
    double coil_mm = 14.0;
    double wire_mm = 0.80;
    double mass_g = 0.0;        // 0 = auto from material + wire volume
    double computed_mass_g = 12.0;
    std::string material = "steel";

    double sr = 44100.0;
    int block = 64;
    int chans = 1;
    const t_sample* in_vec = nullptr;
    t_sample* out_vec = nullptr;

    std::array<SpringChannel, kMaxChans> tanks;
    std::atomic<bool> clear_req{false};

    void recomputeFromGeometry() {
        double rho = 7850.0;      // kg/m^3
        double shear_gpa = 79.0;  // GPa
        double mat_loss = 0.28;
        double mat_bright = 1.0;
        if (material == "brass") {
            rho = 8500.0; shear_gpa = 40.0; mat_loss = 0.36; mat_bright = 0.88;
        } else if (material == "bronze") {
            rho = 8800.0; shear_gpa = 44.0; mat_loss = 0.30; mat_bright = 0.94;
        } else if (material == "copper") {
            rho = 8960.0; shear_gpa = 46.0; mat_loss = 0.42; mat_bright = 0.80;
        } else if (material == "titanium") {
            rho = 4500.0; shear_gpa = 44.0; mat_loss = 0.20; mat_bright = 1.15;
        }

        const double D_m = coil_mm * 0.001;
        const double d_m = wire_mm * 0.001;
        const double wire_len = turns * 3.14159265358979323846 * D_m + length_m * 0.5;
        const double wire_area = 3.14159265358979323846 * (0.5 * d_m) * (0.5 * d_m);
        computed_mass_g = std::max(0.5, rho * wire_area * wire_len * 1000.0);
        const double eff_mass_kg = (mass_g > 0.0 ? mass_g : computed_mass_g) * 0.001;

        // Spring rate k = G * d^4 / (8 * N * D^3)
        const double G = shear_gpa * 1e9;
        const double k_spring = (G * std::pow(d_m, 4.0)) / std::max(1e-12, 8.0 * turns * std::pow(D_m, 3.0));
        const double omega0 = std::sqrt(std::max(1.0, k_spring / std::max(1e-5, eff_mass_kg)));

        // Helical shear/flexural wave travel time scales with wire length, turns, and mass
        const double mass_factor = std::sqrt(std::max(0.2, eff_mass_kg / 0.012));
        const double raw_delay = (8.0 + length_m * 42.0 + turns * 0.14) * mass_factor;
        delay_ms = std::clamp(raw_delay, 5.0, 250.0);

        // More turns & higher coil-to-wire index D/d -> stronger chirp dispersion
        const double spring_index = D_m / std::max(1e-4, d_m);
        dispersion = std::clamp(0.25 + 0.0028 * turns + 0.015 * spring_index, 0.0, 0.98);
        cutoff_hz = std::clamp((1400.0 + omega0 * 1.8) * mat_bright / std::pow(mass_factor, 0.35), 400.0, 8500.0);
        decay_s = std::clamp((1.2 + 0.012 * turns) * (1.0 - 0.35 * mat_loss) * std::sqrt(mass_factor), 0.25, 12.0);
        damp = std::clamp(mat_loss + 0.04 * (mass_factor - 1.0), 0.05, 0.90);
    }

    void setup(const gramsci::ArgParser& p) {
        delay_ms = std::clamp(static_cast<double>(p.getFloat("delay", p.getPositionalFloat(0, 38.0f))), 5.0, 250.0);
        decay_s = std::clamp(static_cast<double>(p.getFloat("decay t60", p.getPositionalFloat(1, 2.4f))), 0.1, 15.0);
        dispersion = std::clamp(static_cast<double>(p.getFloat("dispersion chirp", p.getPositionalFloat(2, 0.78f))), 0.0, 1.0);
        cutoff_hz = std::clamp(static_cast<double>(p.getFloat("cutoff fc", 2800.0f)), 300.0, 9000.0);
        damp = std::clamp(static_cast<double>(p.getFloat("damp hfdamp", 0.32f)), 0.0, 0.98);
        tension = std::clamp(static_cast<double>(p.getFloat("tension", 0.50f)), 0.0, 1.0);
        drive = std::clamp(static_cast<double>(p.getFloat("drive", 0.12f)), 0.0, 1.0);
        mix = std::clamp(static_cast<double>(p.getFloat("mix", 1.0f)), 0.0, 1.0);
        gain = std::clamp(static_cast<double>(p.getFloat("gain amp", 1.0f)), 0.0, 4.0);
        spread = std::clamp(static_cast<double>(p.getFloat("spread", 0.15f)), 0.0, 1.0);

        bool has_geom = false;
        if (p.has("length")) { length_m = std::clamp(static_cast<double>(p.getFloat("length", 0.35f)), 0.05, 2.0); has_geom = true; }
        if (p.has("turns")) { turns = std::clamp(static_cast<double>(p.getFloat("turns", 120.0f)), 10.0, 500.0); has_geom = true; }
        if (p.has("coil_mm")) { coil_mm = std::clamp(static_cast<double>(p.getFloat("coil_mm", 14.0f)), 3.0, 60.0); has_geom = true; }
        if (p.has("wire_mm")) { wire_mm = std::clamp(static_cast<double>(p.getFloat("wire_mm", 0.80f)), 0.2, 4.0); has_geom = true; }
        if (p.has("mass")) { mass_g = std::clamp(static_cast<double>(p.getFloat("mass", 0.0f)), 0.0, 1000.0); has_geom = true; }
        if (p.has("material")) { material = p.getString("material", "steel"); has_geom = true; }
        if (has_geom) recomputeFromGeometry();

        sr = sys_getsr() > 0 ? static_cast<double>(sys_getsr()) : 44100.0;
        for (int c = 0; c < kMaxChans; ++c) {
            tanks[c].rng = 0x13579BDFu + static_cast<uint32_t>(c * 7919);
            tanks[c].prepare(sr);
        }

        boxSetup(p);
        createDspOutlets(1);
        createInlets(2);
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            for (auto& t : tanks) t.prepare(sr);
        }
        block = sp[0]->s_n;
        chans = std::clamp(sp[0]->s_nchans, 1, kMaxChans);
        in_vec = sp[0]->s_vec;
        signal_setmultiout(&sp[1], chans);
        out_vec = sp[1]->s_vec;
        dsp_add(&GrPhysResSpring::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        auto* x = reinterpret_cast<GrPhysResSpring*>(w[1]);
        x->processBlock();
        return w + 2;
    }

    void processBlock() {
        double d_ms, dec, disp, fc, dmp, tens, drv, mx, gn, spr;
        {
            gramsci::StateLock lk(stateMutex());
            if (clear_req.exchange(false)) {
                for (int c = 0; c < kMaxChans; ++c) tanks[c].reset();
            }
            d_ms = delay_ms;
            dec = decay_s;
            disp = dispersion;
            fc = cutoff_hz;
            dmp = damp;
            tens = tension;
            drv = drive;
            mx = mix;
            gn = gain;
            spr = spread;
        }

        // First-order allpass coefficient from cutoff & dispersion:
        // Negative `a` delays high frequencies more than low frequencies around fc.
        const double w = std::clamp(kTwoPi * fc / sr, 0.02, 2.8);
        const double base_a = (1.0 - std::tan(w * 0.5)) / (1.0 + std::tan(w * 0.5));
        const double ap_a = -std::clamp(disp * 0.88 * std::max(0.25, base_a + 0.35), 0.0, 0.86);

        // Lowpass damping coefficient (0 = bright, 0.88 = strong HF damping)
        const double lp_g = std::clamp(dmp * 0.88, 0.0, 0.88);
        // DC blocker pole (~12 Hz)
        const double dc_r = 1.0 - std::clamp(kTwoPi * 12.0 / sr, 0.0005, 0.02);
        const double drive_amt = 1.0 + drv * 4.0;
        // Divide by drive_amt (NOT tanh(drive_amt)) so small-signal loop gain stays <= 1.0!
        const double drive_inv = 1.0 / drive_amt;

        // Parameter smoothing (~18 ms time constant) so live adjustments never click
        const double sm_c = 1.0 - std::exp(-1.0 / std::max(1.0, 0.018 * sr));

        const int n = block;
        for (int c = 0; c < chans; ++c) {
            SpringChannel& t = tanks[c];
            const t_sample* in = in_vec + c * n;
            t_sample* out = out_vec + c * n;
            const int sz = static_cast<int>(t.buf.size());

            // Slight length offset per channel for stereo/multichannel spring tanks
            const double ch_ratio = (chans > 1)
                ? (1.0 + spr * 0.28 * (static_cast<double>(c) / static_cast<double>(chans - 1) - 0.5))
                : 1.0;
            const double loop_ms = std::clamp(d_ms * ch_ratio, 4.0, 250.0);
            const double target_delay = loop_ms * 0.001 * sr;
            const double target_fb = std::clamp(std::pow(10.0, (-3.0 * loop_ms * 0.001) / std::max(0.08, dec)), 0.0, 0.9985);

            if (!t.sm_init) {
                t.sm_delay_samps = target_delay;
                t.sm_ap_a = ap_a;
                t.sm_lp_g = lp_g;
                t.sm_fb = target_fb;
                t.sm_tens = tens;
                t.sm_mix = mx;
                t.sm_gain = gn;
                t.sm_init = true;
            }

            for (int i = 0; i < n; ++i) {
                t.sm_delay_samps += (target_delay - t.sm_delay_samps) * sm_c;
                t.sm_ap_a += (ap_a - t.sm_ap_a) * sm_c;
                t.sm_lp_g += (lp_g - t.sm_lp_g) * sm_c;
                t.sm_fb += (target_fb - t.sm_fb) * sm_c;
                t.sm_tens += (tens - t.sm_tens) * sm_c;
                t.sm_mix += (mx - t.sm_mix) * sm_c;
                t.sm_gain += (gn - t.sm_gain) * sm_c;

                const double dry = static_cast<double>(in[i]);

                // Internal percussive strike/pluck excitation
                double exc = 0.0;
                if (t.strike_phase < 1.0 && t.strike_env > 1e-6) {
                    const double env = std::sin(3.14159265358979323846 * t.strike_phase);
                    exc = t.strike_env * env * (0.65 + 0.35 * t.nextNoise());
                    t.strike_phase += t.strike_inc;
                    if (t.strike_phase >= 1.0) t.strike_env = 0.0;
                }

                // Read main dispersive delay and fast longitudinal metallic tap
                const double long_samples = std::max(4.0, t.sm_delay_samps * (0.23 + 0.10 * t.sm_tens));
                const double d_main = t.readFrac(t.sm_delay_samps);
                const double d_long = t.readFrac(long_samples);
                const double d_long_hp = d_long - t.hp_state;
                t.hp_state = t.hp_state + 0.18 * (d_long - t.hp_state);
                const double ripple = d_long_hp * (0.06 + 0.18 * t.sm_tens);

                // Dispersive allpass cascade
                double y = d_main;
                const double cur_ap = t.sm_ap_a;
                if (std::abs(cur_ap) > 0.0005) {
                    for (int s = 0; s < kAllpassStages; ++s) {
                        const double v = y - cur_ap * t.ap_z[s];
                        const double ap_out = cur_ap * v + t.ap_z[s];
                        t.ap_z[s] = v;
                        y = ap_out;
                    }
                }

                // Damping lowpass + DC block (bounded gain even at low damp)
                t.lp_state = t.lp_state + (1.0 - t.sm_lp_g) * (y - t.lp_state);
                const double dc_in = t.lp_state * (1.0 - 0.12 * t.sm_tens) + ripple * 0.4;
                const double dc_out = dc_in - t.dc_x1 + dc_r * t.dc_y1;
                t.dc_x1 = dc_in;
                t.dc_y1 = dc_out;

                // Soft magnetic transducer saturation (unit small-signal gain)
                double next_in = dry + exc + dc_out * t.sm_fb;
                if (drv > 0.001) {
                    next_in = std::tanh(next_in * drive_amt) * drive_inv;
                }
                if (!std::isfinite(next_in)) next_in = 0.0;

                t.buf[t.write_pos] = next_in;
                t.write_pos = (t.write_pos + 1) % sz;

                const double wet = (dc_out + ripple * 0.35) * t.sm_gain;
                out[i] = static_cast<t_sample>(dry * (1.0 - t.sm_mix) + wet * t.sm_mix);
            }
        }
    }

    void onLoadbang() {}

    void onBang(int) {
        gramsci::StateLock lk(stateMutex());
        for (int c = 0; c < kMaxChans; ++c) tanks[c].triggerStrike(0.85, sr, false);
    }

    void onInlet(int id, t_symbol* s, int argc, t_atom* argv) {
        if (id == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) {
            setParam("delay", argc, argv);
        } else if (id == 0 && s == gensym("bang")) {
            onBang(0);
        }
    }

    bool selectTankPreset(const std::string& name) {
        if (name == "tank") {
            delay_ms = 38.0; decay_s = 2.4; dispersion = 0.78; cutoff_hz = 2800.0;
            damp = 0.32; tension = 0.50; drive = 0.12; mix = 0.40;
        } else if (name == "boing") {
            delay_ms = 24.0; decay_s = 2.6; dispersion = 0.94; cutoff_hz = 2200.0;
            damp = 0.50; tension = 0.72; drive = 0.12; mix = 1.0;
        } else if (name == "short") {
            delay_ms = 18.0; decay_s = 1.1; dispersion = 0.65; cutoff_hz = 3600.0;
            damp = 0.50; tension = 0.60; drive = 0.10; mix = 0.45;
        } else if (name == "long") {
            delay_ms = 68.0; decay_s = 5.5; dispersion = 0.85; cutoff_hz = 2100.0;
            damp = 0.45; tension = 0.38; drive = 0.12; mix = 0.50;
        } else if (name == "coil") {
            delay_ms = 14.0; decay_s = 3.0; dispersion = 0.90; cutoff_hz = 3200.0;
            damp = 0.50; tension = 0.85; drive = 0.14; mix = 1.0;
        } else {
            return false;
        }
        return true;
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const float v = num ? atom_getfloat(argv) : 0.0f;

        if (key == "bang" || key == "strike" || key == "hit") {
            const double vel = num ? static_cast<double>(v) : 0.85;
            gramsci::StateLock lk(stateMutex());
            for (int c = 0; c < kMaxChans; ++c) tanks[c].triggerStrike(vel, sr, false);
            return true;
        }
        if (key == "pluck") {
            const double vel = num ? static_cast<double>(v) : 0.80;
            gramsci::StateLock lk(stateMutex());
            for (int c = 0; c < kMaxChans; ++c) tanks[c].triggerStrike(vel, sr, true);
            return true;
        }
        if (key == "clear") {
            clear_req.store(true);
            return true;
        }
        if (key == "preset" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
            const char* sym = atom_getsymbol(argv)->s_name;
            if (!selectTankPreset(sym ? sym : "")) return false;
            repaint(gramsci::LAYER_MAIN);
            return true;
        }
        if (key == "material" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
            const char* sym = atom_getsymbol(argv)->s_name;
            material = sym ? sym : "steel";
            recomputeFromGeometry();
            repaint(gramsci::LAYER_MAIN);
            return true;
        }
        if (!num) return false;

        if (key == "length") {
            length_m = std::clamp(static_cast<double>(v), 0.05, 2.0);
            recomputeFromGeometry();
        } else if (key == "turns" || key == "coils") {
            turns = std::clamp(static_cast<double>(v), 10.0, 500.0);
            recomputeFromGeometry();
        } else if (key == "coil_mm" || key == "diameter") {
            coil_mm = std::clamp(static_cast<double>(v), 3.0, 60.0);
            recomputeFromGeometry();
        } else if (key == "wire_mm" || key == "thickness") {
            wire_mm = std::clamp(static_cast<double>(v), 0.2, 4.0);
            recomputeFromGeometry();
        } else if (key == "mass" || key == "mass_g") {
            mass_g = std::clamp(static_cast<double>(v), 0.0, 1000.0);
            recomputeFromGeometry();
        } else if (key == "delay") delay_ms = std::clamp(static_cast<double>(v), 5.0, 250.0);
        else if (key == "decay" || key == "t60") decay_s = std::clamp(static_cast<double>(v), 0.1, 15.0);
        else if (key == "dispersion" || key == "chirp") dispersion = std::clamp(static_cast<double>(v), 0.0, 1.0);
        else if (key == "cutoff" || key == "fc") cutoff_hz = std::clamp(static_cast<double>(v), 300.0, 9000.0);
        else if (key == "damp" || key == "hfdamp") damp = std::clamp(static_cast<double>(v), 0.0, 0.98);
        else if (key == "tension") tension = std::clamp(static_cast<double>(v), 0.0, 1.0);
        else if (key == "drive") drive = std::clamp(static_cast<double>(v), 0.0, 1.0);
        else if (key == "mix") mix = std::clamp(static_cast<double>(v), 0.0, 1.0);
        else if (key == "gain" || key == "amp") gain = std::clamp(static_cast<double>(v), 0.0, 4.0);
        else if (key == "spread") spread = std::clamp(static_cast<double>(v), 0.0, 1.0);
        else return false;

        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Spring Geometry");
        b.addFloat("Length (m)", "length", static_cast<float>(length_m), 0.05f, 2.0f);
        b.addFloat("Turns (coils)", "turns", static_cast<float>(turns), 10.0f, 500.0f);
        b.addFloat("Coil diameter (mm)", "coil_mm", static_cast<float>(coil_mm), 3.0f, 60.0f);
        b.addFloat("Wire diameter (mm)", "wire_mm", static_cast<float>(wire_mm), 0.2f, 4.0f);
        b.addFloat("Mass (g, 0 = auto)", "mass", static_cast<float>(mass_g), 0.0f, 1000.0f);
        b.section("Metal Spring");
        b.addFloat("Delay (ms)", "delay", static_cast<float>(delay_ms), 5.0f, 250.0f);
        b.addFloat("Decay T60 (s)", "decay", static_cast<float>(decay_s), 0.1f, 15.0f);
        b.addFloat("Dispersion (chirp)", "dispersion", static_cast<float>(dispersion), 0.0f, 1.0f);
        b.addFloat("Cutoff (Hz)", "cutoff", static_cast<float>(cutoff_hz), 300.0f, 9000.0f);
        b.addFloat("Damping", "damp", static_cast<float>(damp), 0.0f, 0.98f);
        b.addFloat("Tension", "tension", static_cast<float>(tension), 0.0f, 1.0f);
        b.addFloat("Drive", "drive", static_cast<float>(drive), 0.0f, 1.0f);
        b.addFloat("Mix (dry/wet)", "mix", static_cast<float>(mix), 0.0f, 1.0f);
        b.addFloat("Gain", "gain", static_cast<float>(gain), 0.0f, 4.0f);
        b.addFloat("Spread (multichannel)", "spread", static_cast<float>(spread), 0.0f, 1.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %.0f ms  T60 %.1f s  disp %.2f", delay_ms, decay_s, dispersion);
    }
};

}  // namespace

extern "C" void setup_gr0x2ephys0x2eres0x2espring_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysResSpring::registerClass("gr.phys.res.spring~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2ephys0x2eres0x2espring0x7e(void) {
    setup_gr0x2ephys0x2eres0x2espring_tilde();
}
