#pragma once

/**
 * @file gr_wind.h
 * @brief Wind instrument models shared by gr.phys.reed~, gr.phys.flute~ and gr.phys.freereed~.
 *        No Pd dependency, so the models can be tested on their own.
 *
 * ReedVoice (single and double reeds)
 *   The reed is a damped oscillator that modulates a Bernoulli flow. All quantities are
 *   normalised: pressures by the reed closing pressure, flow by that pressure over the bore
 *   impedance. A cylindrical bore is one delay line closed at the reed (odd harmonics). A conical
 *   bore uses the two-cylinder equivalent (all harmonics): the main tube in parallel with a short
 *   tube as long as the missing apex of the cone (Ollivier, Dalmont and Kergomard, 2004).
 *   Double reeds add the pressure drop in the narrow reed channel (Almeida, Vergez and Causse,
 *   2007). At each sample the flow equation is solved in closed form.
 *
 * FluteVoice (air jet)
 *   The jet leaving the lips takes some time to reach the labium; the acoustic field deflects it
 *   on the way, and the flow it injects on either side of the edge drives the pipe (Fletcher and
 *   Rossing, ch. 16). The transit time shrinks as the breath pressure rises, which is what makes
 *   the pipe overblow.
 *
 * FreeReedVoice (accordion, bandoneon, harmonica)
 *   A metal tongue swinging through a slot. The inertia of the air feeding the slot delays the
 *   pressure with respect to the opening, which turns into negative damping and sustains the
 *   motion without any resonator (Ricot, Causse and Misdariis, 2005). The pitch is the tongue's.
 */

#include "gr_phys.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace gramsci::phys::wind {

constexpr double kSoundSpeed = 343.0;

// Peaking filter used for the fixed resonances (formants) of an instrument body
struct Peak {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;

    void reset() noexcept { x1 = x2 = y1 = y2 = 0; }

    void set(double hz, double q, double db, double sr) noexcept {
        const double f = std::clamp(hz, 20.0, 0.45 * sr);
        const double A = std::pow(10.0, db / 40.0);
        const double w = kTwoPi * f / sr;
        const double al = std::sin(w) / (2.0 * std::max(0.1, q));
        const double n = 1.0 / (1.0 + al / A);
        b0 = (1.0 + al * A) * n;
        b1 = -2.0 * std::cos(w) * n;
        b2 = (1.0 - al * A) * n;
        a1 = b1;
        a2 = (1.0 - al / A) * n;
    }

    double process(double x) noexcept {
        const double y = flushDenormal(b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2);
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        return y;
    }
};

// One-pole lowpass in double, with its phase delay (needed to keep the pipe in tune)
struct Lowpass {
    double a = 0.0, z = 0.0;
    void reset() noexcept { z = 0.0; }
    void set(double hz, double sr) noexcept { a = std::exp(-kTwoPi * std::clamp(hz, 5.0, 0.45 * sr) / sr); }
    double process(double x) noexcept {
        z = flushDenormal((1.0 - a) * x + a * z);
        return z;
    }
    double phaseDelay(double hz, double sr) const noexcept {
        const double w = kTwoPi * hz / sr;
        return std::atan2(a * std::sin(w), 1.0 - a * std::cos(w)) / w;
    }
};

// Delay line read with a total delay of d samples (d >= 2)
struct Delay {
    FracDelayLagrange3 line;
    void reset() noexcept { line.reset(); }
    void push(double x) noexcept { line.push(static_cast<float>(x)); }
    double read(double d) const noexcept { return line.read(d - 1.0); }
};

// Slow random value in about [-1, 1], for turbulence and the unsteadiness of a player
struct Turbulence {
    Rng rng;
    Lowpass lp;
    double white() noexcept { return rng.bipolar(); }
    double slow() noexcept { return lp.process(rng.bipolar()) * 6.0; }
};

struct Vibrato {
    double phase = 0.0;
    double next(double rate, double sr) noexcept {
        phase += rate / sr;
        if (phase >= 1.0) phase -= 1.0;
        return std::sin(kTwoPi * phase);
    }
};

// ---------------------------------------------------------------------------------------------
// Reed instruments
// ---------------------------------------------------------------------------------------------

struct ReedPreset {
    const char* name;
    double freq, lo, hi;      // default note and sounding range (Hz)
    double reedHz;            // reed resonance
    double reedDamp;          // reed damping (1/Q)
    double zeta;              // mouthpiece opening parameter
    double apex;              // missing cone length / total length; 0 = cylinder
    double channel;           // double-reed channel resistance
    double cutoff;            // tone-hole cutoff: below it the sound is reflected, above it radiates
    double loss;              // loop gain per round trip
    double f1, g1;            // first formant (Hz, dB)
    double f2, g2;            // second formant
    double level;             // output calibration
    double noise;             // breath noise
};

inline const std::array<ReedPreset, 18>& reedPresets() {
    static const std::array<ReedPreset, 18> t = {{
        // name              freq    lo     hi    reed  damp  zeta  apex  chan  cutoff loss   f1    g1   f2    g2  level noise
        {"clarinet",        233.08, 146.8, 1568, 2400, 0.55, 0.36, 0.00, 0.00, 1500, 0.955, 1500,  3, 3500,  2, 1.00, 0.30},
        {"clarinet_a",      220.00, 138.6, 1480, 2300, 0.55, 0.36, 0.00, 0.00, 1450, 0.955, 1450,  3, 3300,  2, 1.00, 0.30},
        {"clarinet_eb",     311.13, 196.0, 2093, 3000, 0.55, 0.34, 0.00, 0.00, 2000, 0.950, 1900,  4, 4200,  3, 0.95, 0.30},
        {"alto_clarinet",   155.56,  98.0, 1047, 1800, 0.60, 0.38, 0.00, 0.00, 1100, 0.955, 1050,  3, 2600,  2, 1.00, 0.35},
        {"basset_horn",     138.59,  87.3, 1047, 1700, 0.60, 0.38, 0.00, 0.00, 1050, 0.955, 1000,  4, 2400,  2, 1.00, 0.35},
        {"bass_clarinet",   116.54,  58.3,  784, 1400, 0.65, 0.40, 0.00, 0.00,  800, 0.960,  750,  4, 2000,  2, 1.05, 0.40},
        {"contra_clarinet",  58.27,  36.7,  466,  900, 0.70, 0.42, 0.00, 0.00,  500, 0.960,  450,  4, 1300,  3, 1.10, 0.45},
        {"oboe",             440.00, 233.1, 1568, 3200, 0.40, 0.48, 0.30, 0.012, 1650, 0.950, 1150, 9, 3000, 7, 0.80, 0.20},
        {"oboe_damore",      329.63, 207.7, 1245, 2800, 0.40, 0.48, 0.30, 0.012, 1350, 0.950, 1050, 9, 2600, 6, 0.80, 0.20},
        {"english_horn",     261.63, 164.8, 932, 2400, 0.40, 0.48, 0.30, 0.012, 1125, 0.950, 950, 10, 2200, 5, 0.80, 0.22},
        {"bassoon",          130.81, 58.3, 622, 1800, 0.40, 0.48, 0.30, 0.012, 675, 0.950, 480, 11, 1200, 5, 0.80, 0.30},
        {"contrabassoon",    65.41, 29.1, 233, 1100, 0.40, 0.48, 0.30, 0.012, 375, 0.950, 240, 11, 650, 5, 0.85, 0.40},
        {"soprano_sax",      392.00, 207.7, 1245, 2800, 0.40, 0.48, 0.30, 0.000, 1500, 0.950, 1400, 5, 3200, 3, 0.80, 0.30},
        {"alto_sax",         261.63, 138.6, 880, 2300, 0.40, 0.48, 0.30, 0.000, 1125, 0.950, 900, 5, 2300, 3, 0.80, 0.35},
        {"tenor_sax",        196.00, 103.8, 622, 1800, 0.40, 0.48, 0.30, 0.000, 825, 0.950, 650, 5, 1700, 3, 0.80, 0.40},
        {"baritone_sax",     130.81, 69.3, 440, 1400, 0.40, 0.48, 0.30, 0.000, 600, 0.950, 450, 5, 1200, 3, 0.85, 0.45},
        {"chalumeau",       220.00, 130.8,  523, 1900, 0.70, 0.34, 0.00, 0.00,  900, 0.950,  800,  3, 2000,  1, 1.00, 0.40},
        {"duduk",           220.00, 146.8,  440, 1300, 0.80, 0.42, 0.00, 0.006,  800, 0.945,  650,  7, 1500,  4, 1.00, 0.45},
    }};
    return t;
}

struct ReedParams {
    double freq = 233.08;
    double pressure = 0.5;   // 0 silent, 0.1 soft .. 1 loud
    double emb = 1.0;        // lip: scales the reed resonance
    double stiff = 0.5;      // reed strength: harder reeds open less
    double bright = 0.5;     // scales the tone-hole cutoff
    double noise = 1.0;      // scales the preset breath noise
    double vibRate = 5.0;
    double vibDepth = 0.0;
};

class ReedVoice {
public:
    void init(double sampleRate) noexcept {
        sr_ = sampleRate > 0 ? sampleRate : 44100.0;
        turb_.rng.seed(0x4EED0001u);
        turb_.lp.set(900.0, sr_);
        smooth_.set(30.0, sr_);
        pitchSmooth_.set(40.0, sr_);
        reset();
        configure();
    }

    void reset() noexcept {
        main_.reset();
        apex_.reset();
        refl_.reset();
        radLp_.reset();
        smooth_.reset();
        pitchSmooth_.reset();
        formant1_.reset();
        formant2_.reset();
        y_ = vy_ = p_ = dc_ = dcx_ = 0.0;
        pitchPrimed_ = false;
    }

    void setPreset(const ReedPreset& pr) noexcept {
        pr_ = pr;
        configure();
    }

    void setParams(const ReedParams& p) noexcept {
        prm_ = p;
        configure();
    }

    const ReedPreset& preset() const noexcept { return pr_; }

    // Length of an ideal pipe with the same pitch, in metres
    double pipeLength() const noexcept {
        return kSoundSpeed / ((pr_.apex > 0.0 ? 2.0 : 4.0) * std::max(10.0, prm_.freq));
    }

    // pressureMod is added to the breath pressure, force is an extra wave fed into the pipe
    double process(double pressureMod, double force) noexcept {
        const double vib = vib_.next(prm_.vibRate, sr_);
        const double target = std::clamp(prm_.pressure + pressureMod, 0.0, 1.5);
        const double breath = smooth_.process(target);
        // dimensionless mouth pressure: oscillation starts around 1/3, the reed closes at 1
        const double on = std::min(1.0, breath * 12.0);
        double gamma = on * (0.36 + 0.46 * breath) * (1.0 + prm_.vibDepth * 0.12 * vib);
        const double turb = turb_.white();
        gamma *= 1.0 + 0.09 * prm_.noise * pr_.noise * turb_.slow() * 0.5;

        if (!pitchPrimed_) {
            pitchSmooth_.z = prm_.freq;
            pitchPrimed_ = true;
        }
        const double f = pitchSmooth_.process(prm_.freq) * (1.0 + prm_.vibDepth * 0.006 * vib);
        const bool cone = pr_.apex > 0.0;
        double d1, d2 = 0.0;
        const double filterDelay = refl_.phaseDelay(f, sr_) + reedDelay_;
        if (cone) {
            d1 = (1.0 - pr_.apex) * sr_ / f - filterDelay;
            d2 = pr_.apex * sr_ / f;
        } else {
            d1 = 0.5 * sr_ / f - filterDelay;
        }
        d1 = std::max(2.0, d1);

        // waves coming back to the reed
        const double end = main_.read(d1);
        const double back1 = -pr_.loss * refl_.process(end);
        double back2 = 0.0, ph, z;
        if (cone) {
            back2 = -pr_.loss * apex_.read(std::max(2.0, d2));
            ph = back1 + back2;
            z = 0.5;
        } else {
            ph = 2.0 * back1;
            z = 1.0;
        }
        ph += force;

        // reed motion, driven by the pressure difference (previous sample)
        const double wr = reedW_;
        vy_ += wr * (wr * (p_ - gamma - y_) - pr_.reedDamp * vy_) / sr_;
        y_ += vy_ / sr_;
        if (y_ < -1.15) {           // the reed hits the lay
            y_ = -1.15;
            if (vy_ < 0.0) vy_ = 0.0;
        }
        y_ = std::min(y_, 2.0);
        const double h = std::max(0.0, 1.0 + y_);

        // flow through the reed, solved together with the pipe: s = sqrt(|pressure drop|)
        const double zh = zeta_ * h;
        const double c = gamma - ph;
        const double A = 1.0 + pr_.channel * 10.0 * zh * zh;
        const double B = z * zh;
        const double s = (-B + std::sqrt(B * B + 4.0 * A * std::fabs(c))) / (2.0 * A);
        double u = (c >= 0.0 ? 1.0 : -1.0) * zh * s;
        u += turb * 0.012 * prm_.noise * pr_.noise * std::sqrt(std::max(0.0, gamma)) * h;
        p_ = flushDenormal(z * u + ph);
        p_ = std::clamp(p_, -3.0, 3.0);

        main_.push(p_ - back1);
        if (cone) apex_.push(p_ - back2);

        // what leaves the pipe: the part the tone-hole lattice does not reflect
        const double radiated = end - 0.92 * radLp_.process(end);
        double out = formant2_.process(formant1_.process(radiated));
        dc_ = flushDenormal(out - dcx_ + 0.995 * dc_);
        dcx_ = out;
        return dc_ * pr_.level * outGain_;
    }

private:
    void configure() noexcept {
        const double f = std::clamp(prm_.freq, 15.0, 0.2 * sr_);
        // above the cutoff region the pipe must still reflect the fundamental
        const double cut = std::max(pr_.cutoff * (0.6 + 0.8 * prm_.bright), 2.6 * f);
        refl_.set(cut, sr_);
        radLp_.set(cut, sr_);
        const double rf = std::clamp(pr_.reedHz * std::clamp(prm_.emb, 0.4, 2.5), 200.0, 0.17 * sr_);
        reedW_ = kTwoPi * rf;
        // the reed gives way to the pressure with a short lag, which lengthens the pipe
        reedDelay_ = pr_.reedDamp * sr_ / (kTwoPi * rf) * pr_.zeta;
        // in a cylinder the pitch also drops as the note approaches the reed resonance (measured)
        if (pr_.apex <= 0.0) reedDelay_ += 0.082 * sr_ * f / (rf * rf);
        zeta_ = pr_.zeta * (1.35 - 0.7 * std::clamp(prm_.stiff, 0.0, 1.0));
        formant1_.set(pr_.f1, 3.0, pr_.g1, sr_);
        formant2_.set(pr_.f2, 3.5, pr_.g2, sr_);
        outGain_ = 1.7;
    }

    double sr_ = 44100.0;
    ReedPreset pr_ = reedPresets()[0];
    ReedParams prm_;
    Delay main_, apex_;
    Lowpass refl_, radLp_, smooth_, pitchSmooth_;
    Peak formant1_, formant2_;
    Turbulence turb_;
    Vibrato vib_;
    double reedW_ = kTwoPi * 2400.0, zeta_ = 0.35, reedDelay_ = 0.0, outGain_ = 1.0;
    double y_ = 0, vy_ = 0, p_ = 0, dc_ = 0, dcx_ = 0;
    bool pitchPrimed_ = false;
};

// ---------------------------------------------------------------------------------------------
// The air jet on its own: lips, air sheet and edge. It needs a resonator: it takes the wave coming
// back to the mouth and returns the wave sent into the pipe. Used by FluteVoice (stable, but the
// register is chosen at the attack; gr.phys.jet~ uses JetDrive below).
// ---------------------------------------------------------------------------------------------

class JetExciter {
public:
    struct Shape {
        double jet;       // jet transit time at nominal pressure, in periods
        double offset;    // labium off the jet centre
        double gain;      // how strongly the pipe deflects the jet
        double noise;     // breath noise
    };

    void init(double sampleRate) noexcept {
        sr_ = sampleRate > 0 ? sampleRate : 44100.0;
        turb_.rng.seed(0xF1u * 0x01010101u);
    }

    void reset() noexcept {
        line_.reset();
        lp_.reset();
        srcLp_.reset();
        band_.reset();
        turbulence_ = 0.0;
    }

    // f: note of the resonator; cut: the frequency above which it stops reflecting
    void tune(double f, double cut) noexcept {
        lp_.set(std::max(2.0 * cut, 8.0 * f), sr_);
        delayComp_ = lp_.phaseDelay(f, sr_);
        srcLp_.set(f, sr_);
        band_.set(std::min(7.0 * f, 0.4 * sr_), 0.8, 12.0, sr_);
    }

    // back: wave returning to the mouth; force: extra wave; period in samples.
    // Returns the wave sent into the resonator.
    double process(double back, double force, double breath, double period, const Shape& s) noexcept {
        // the jet speed grows with the square root of the pressure; the transit time falls with it
        const double speed = std::sqrt(std::max(0.04, breath) / 0.5);
        const double tau = std::max(2.0, s.jet * period / speed - delayComp_);
        const double w = turb_.white();
        const double hiss = band_.process(w);
        line_.push(back + force + 0.05 * s.noise * hiss * std::min(1.0, breath * 2.0));
        const double eta = lp_.process(line_.read(tau));

        const double t0 = std::tanh(s.offset);
        const double side = std::tanh(s.gain * eta + s.offset) - t0;
        // The pipe is driven by the rate of change of the flow split by the edge. Taken above the
        // note (a highpass at the played frequency) it favours the fundamental at normal pressure
        // and the octave when the jet gets faster.
        const double src = side - srcLp_.process(side);
        // small-signal gain of the jet around the loop
        const double k = 0.58 * std::min(1.0, breath * 4.0) * (0.55 + 0.45 * speed);
        const double amp = k / (s.gain * std::max(0.2, 1.0 - t0 * t0));
        turbulence_ = 0.012 * s.noise * breath * hiss;

        return std::clamp(back + amp * src + turbulence_ + force, -3.0, 3.0);
    }

    // breath noise made at the edge in the last sample
    double turbulence() const noexcept { return turbulence_; }

private:
    double sr_ = 44100.0, delayComp_ = 0.0, turbulence_ = 0.0;
    Delay line_;
    Lowpass lp_, srcLp_;
    Peak band_;
    Turbulence turb_;
};

// ---------------------------------------------------------------------------------------------
// The jet-drive model, for gr.phys.jet~ -> gr.phys.bore~. The acoustic velocity in the mouth moves
// the jet where it leaves the lips; the disturbance travels to the edge (a delay set by the breath),
// and the pipe is driven by how fast the flow split by the edge changes, less the losses of the
// vortices shed there (Fletcher and Rossing, ch. 16; Verge, Hirschberg and Causse, 1997). No filter
// is tied to the played note: the register follows from the phase around the loop, so the note rises
// with the breath, jumps to the octave while it sounds and comes back lower down (hysteresis).
// The constants were searched numerically for that behaviour (tools/teste/wind/jet.py).
// ---------------------------------------------------------------------------------------------

class JetDrive {
public:
    struct Shape {
        double delay;     // jet transit time at nominal pressure, in periods
        double offset;    // labium off the jet centre
        double gain;      // how far the acoustic velocity moves the jet
        double noise;     // breath noise
    };

    static constexpr double kDelay = 0.2445, kGain = 0.241, kOffset = 0.173, kCutoff = 977.0;

    void init(double sampleRate) noexcept {
        sr_ = sampleRate > 0 ? sampleRate : 44100.0;
        turb_.rng.seed(0xF1u * 0x01010101u);
    }

    void reset() noexcept {
        line_.reset();
        lp_.reset();
        band_.reset();
        eta_ = drive_ = turbulence_ = 0.0;
    }

    // f: note of the resonator
    void tune(double f) noexcept {
        lp_.set(std::min(0.45 * sr_, 3.2 * f), sr_);
        delayComp_ = lp_.phaseDelay(f, sr_) + 0.5;
        band_.set(std::min(7.0 * f, 0.4 * sr_), 0.8, 12.0, sr_);
    }

    // back: wave returning to the mouth; force: extra wave; period in samples.
    // Returns the wave sent into the resonator.
    double process(double back, double force, double breath, double period, const Shape& s) noexcept {
        const double speed = std::sqrt(std::max(0.02, breath) / 0.5);
        const double velocity = 2.0 * back + drive_;
        const double hiss = band_.process(turb_.white());
        const double open = std::min(1.0, breath * 2.0);
        line_.push(velocity + (1e-4 + 0.04 * s.noise * hiss) * open);
        const double tau = std::max(2.0, s.delay * period / speed - delayComp_);
        const double eta = lp_.process(line_.read(tau));
        // derivative (unity at the note) of the flow split by the edge. Both samples use the present
        // offset and gain: the player moving them is not a change of flow, and would click
        const double change = (std::tanh(s.gain * eta - s.offset) - std::tanh(s.gain * eta_ - s.offset))
                              * period / kTwoPi;
        eta_ = eta;
        turbulence_ = 0.012 * s.noise * breath * hiss;
        drive_ = std::clamp(0.565 * speed * std::min(1.0, breath * 4.0) * change
                                - 0.0464 * velocity * std::fabs(velocity) + turbulence_,
                            -3.0, 3.0);
        return std::clamp(back + drive_ + force, -3.0, 3.0);
    }

    // breath noise made at the edge in the last sample
    double turbulence() const noexcept { return turbulence_; }

private:
    double sr_ = 44100.0, delayComp_ = 0.0, eta_ = 0.0, drive_ = 0.0, turbulence_ = 0.0;
    Delay line_;
    Lowpass lp_;
    Peak band_;
    Turbulence turb_;
};

// ---------------------------------------------------------------------------------------------
// Flutes (air jet)
// ---------------------------------------------------------------------------------------------

struct FlutePreset {
    const char* name;
    double freq, lo, hi;
    bool stopped;       // closed at the far end: odd harmonics, half the length
    double jet;         // jet transit time at nominal pressure, in periods
    double offset;      // labium off the jet centre: even harmonics
    double gain;        // how strongly the pipe deflects the jet
    double cutoff;      // radiation cutoff
    double loss;        // loop gain per round trip
    double noise;       // breath noise
    double level;
};

inline const std::array<FlutePreset, 9>& flutePresets() {
    static const std::array<FlutePreset, 9> t = {{
        // name            freq    lo     hi   stop   jet  offset gain cutoff loss  noise level
        {"flute",         440.00, 261.6, 2093, false, 0.125, 0.28, 2.6, 3200, 0.90, 0.50, 1.00},
        {"piccolo",       880.00, 587.3, 4186, false, 0.125, 0.25, 2.6, 6000, 0.89, 0.40, 0.85},
        {"alto_flute",    293.66, 196.0, 1397, false, 0.125, 0.30, 2.5, 2300, 0.90, 0.70, 1.05},
        {"bass_flute",    196.00, 130.8,  932, false, 0.125, 0.30, 2.5, 1600, 0.90, 0.90, 1.10},
        {"recorder",      698.46, 523.3, 2093, false, 0.125, 0.10, 3.0, 3800, 0.91, 0.20, 0.90},
        {"recorder_alto", 523.25, 349.2, 1397, false, 0.125, 0.10, 3.0, 3000, 0.91, 0.20, 0.95},
        {"shakuhachi",    392.00, 293.7, 1175, false, 0.125, 0.40, 2.8, 2600, 0.89, 1.50, 1.00},
        {"panpipe",       523.25, 261.6, 1568, true, 0.125, 0.35, 2.4, 3000, 0.88, 1.40, 1.00},
        {"organ_flute",   261.63,  98.0, 1047, false, 0.125, 0.30, 2.4, 1500, 0.89, 0.25, 1.00},
    }};
    return t;
}

struct FluteParams {
    double freq = 440.0;
    double pressure = 0.5;   // 0 silent, 0.5 normal; towards 1.2 it overblows
    double jet = 1.0;        // scales the jet transit time (lip to edge distance)
    double offset = 1.0;     // scales the labium offset
    double bright = 0.5;
    double noise = 1.0;
    double vibRate = 5.0;
    double vibDepth = 0.0;
};

class FluteVoice {
public:
    void init(double sampleRate) noexcept {
        sr_ = sampleRate > 0 ? sampleRate : 44100.0;
        jet_.init(sr_);
        smooth_.set(25.0, sr_);
        pitchSmooth_.set(40.0, sr_);
        reset();
        configure();
    }

    void reset() noexcept {
        bore_.reset();
        jet_.reset();
        refl_.reset();
        radLp_.reset();
        smooth_.reset();
        pitchSmooth_.reset();
        dc_ = dcx_ = 0.0;
        pitchPrimed_ = false;
    }

    void setPreset(const FlutePreset& pr) noexcept {
        pr_ = pr;
        configure();
    }

    void setParams(const FluteParams& p) noexcept {
        prm_ = p;
        configure();
    }

    const FlutePreset& preset() const noexcept { return pr_; }

    double pipeLength() const noexcept {
        return kSoundSpeed / ((pr_.stopped ? 4.0 : 2.0) * std::max(10.0, prm_.freq));
    }

    double process(double pressureMod, double force) noexcept {
        const double vib = vib_.next(prm_.vibRate, sr_);
        const double target = std::clamp(prm_.pressure + pressureMod, 0.0, 1.5);
        double breath = smooth_.process(target);
        breath *= 1.0 + prm_.vibDepth * 0.18 * vib;

        if (!pitchPrimed_) {
            pitchSmooth_.z = prm_.freq;
            pitchPrimed_ = true;
        }
        const double f = pitchSmooth_.process(prm_.freq);
        const double period = sr_ / f;
        const double round = pr_.stopped ? 0.5 * period : period;
        const double d = std::max(2.0, round - refl_.phaseDelay(f, sr_));

        const double end = bore_.read(d);
        const double back = (pr_.stopped ? -pr_.loss : pr_.loss) * refl_.process(end);

        const JetExciter::Shape shape{pr_.jet * prm_.jet, pr_.offset * prm_.offset, pr_.gain,
                                      prm_.noise * pr_.noise};
        bore_.push(jet_.process(back, force, breath, period, shape));
        const double turbulence = jet_.turbulence();

        double out = end - 0.75 * radLp_.process(end) + turbulence * 2.0;
        dc_ = flushDenormal(out - dcx_ + 0.995 * dc_);
        dcx_ = out;
        return dc_ * pr_.level * 0.55;
    }

private:
    void configure() noexcept {
        const double f = std::clamp(prm_.freq, 15.0, 0.2 * sr_);
        const double cut = std::max(pr_.cutoff * (0.6 + 0.8 * prm_.bright), 3.0 * f);
        refl_.set(cut, sr_);
        radLp_.set(cut, sr_);
        jet_.tune(f, cut);
    }

    double sr_ = 44100.0;
    FlutePreset pr_ = flutePresets()[0];
    FluteParams prm_;
    Delay bore_;
    Lowpass refl_, radLp_, smooth_, pitchSmooth_;
    JetExciter jet_;
    Vibrato vib_;
    double dc_ = 0, dcx_ = 0;
    bool pitchPrimed_ = false;
};

// ---------------------------------------------------------------------------------------------
// Free reeds
// ---------------------------------------------------------------------------------------------

constexpr int kMaxTongues = 3;

struct FreeReedPreset {
    const char* name;
    double freq, lo, hi;
    int tongues;
    std::array<double, kMaxTongues> ratio;    // frequency ratio of each tongue
    std::array<double, kMaxTongues> cents;    // detuning (musette beating)
    std::array<double, kMaxTongues> mix;
    double q;           // tongue quality factor
    double inertia;     // inertia of the air in the slot, in reed periods / 2 pi
    double drive;       // tongue deflection per unit pressure
    double thickness;   // plate thickness in units of the rest opening
    double f1, g1;      // box / cover resonance
    double f2, g2;
    double bright;      // radiation corner (Hz)
    double level;
    double pull;        // cents the air load lowers a low note; the tongues are tuned up by this (measured)
};

inline const std::array<FreeReedPreset, 8>& freeReedPresets() {
    static const std::array<FreeReedPreset, 8> t = {{
        {"accordion",    440.0,  41.2, 3520, 2, {1.0, 1.0, 1.0}, {0.0, 9.0, 0.0},    {1.0, 0.8, 0.0},  60, 0.55, 0.9, 0.5,  900, 6, 2600,  5, 5000, 1.00, 48.8},
        {"musette",      440.0,  41.2, 3520, 3, {1.0, 1.0, 1.0}, {-17.0, 0.0, 19.0}, {0.75, 1.0, 0.75}, 60, 0.55, 0.9, 0.5, 1000, 6, 2800,  5, 5500, 0.80, 48.8},
        {"accordion_bassoon", 220.0, 32.7, 880, 2, {0.5, 1.0, 1.0}, {0.0, 4.0, 0.0},  {1.0, 0.45, 0.0},  70, 0.55, 0.9, 0.5,  450, 7, 1400,  4, 2800, 1.00, 48.8},
        {"bandoneon",    293.7,  65.4, 2093, 2, {1.0, 2.0, 1.0}, {0.0, 3.0, 0.0},    {1.0, 0.75, 0.0},  80, 0.60, 1.0, 0.45, 700, 8, 1900,  8, 4200, 0.90, 54.5},
        {"harmonica",    523.3, 196.0, 2637, 1, {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0},    {1.0, 0.0, 0.0},   35, 0.75, 1.1, 0.35, 1200, 8, 3000,  6, 6000, 1.00, 71.0},
        {"blues_harp",   392.0, 196.0, 1568, 1, {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0},    {1.0, 0.0, 0.0},   22, 0.90, 1.4, 0.30, 800, 10, 2200,  8, 4500, 1.00, 96.5},
        {"harmonium",    220.0,  41.2, 1760, 2, {1.0, 1.0, 1.0}, {0.0, 5.0, 0.0},    {1.0, 0.7, 0.0},   90, 0.45, 0.8, 0.6,  500, 7, 1100,  5, 2200, 1.00, 37.0},
        {"melodica",     440.0, 174.6, 1397, 1, {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0},    {1.0, 0.0, 0.0},   45, 0.65, 1.0, 0.4, 1400, 7, 3200,  4, 5000, 1.00, 58.0},
    }};
    return t;
}

struct FreeReedParams {
    double freq = 440.0;
    double pressure = 0.5;   // bellows or breath
    double detune = 1.0;     // scales the preset detuning
    double bend = 0.0;       // semitones, applied to the tongues
    double cup = 0.0;        // hands around a harmonica: 0 open .. 1 closed
    double bright = 0.5;
    double noise = 1.0;
    double vibRate = 5.0;
    double vibDepth = 0.0;   // bellows shake or breath vibrato
};

class FreeReedVoice {
public:
    void init(double sampleRate) noexcept {
        sr_ = sampleRate > 0 ? sampleRate : 44100.0;
        turb_.rng.seed(0xF4EE4EEDu);
        turb_.lp.set(2000.0, sr_);
        smooth_.set(12.0, sr_);
        reset();
        configure();
    }

    void reset() noexcept {
        for (int i = 0; i < kMaxTongues; ++i) {
            Tongue& t = tg_[i];
            t = Tongue{};
            t.y = 1.0;
            t.v = 0.0;
        }
        smooth_.reset();
        radLp_.reset();
        toneLp_.reset();
        box1_.reset();
        box2_.reset();
        cupF_.reset();
        dc_ = dcx_ = 0.0;
    }

    void setPreset(const FreeReedPreset& pr) noexcept {
        pr_ = pr;
        configure();
    }

    void setParams(const FreeReedParams& p) noexcept {
        prm_ = p;
        configure();
    }

    const FreeReedPreset& preset() const noexcept { return pr_; }

    // Starts the tongues moving, as the first puff of air does
    void kick() noexcept {
        for (int i = 0; i < pr_.tongues; ++i)
            if (std::fabs(tg_[i].v) < 1e-3 && std::fabs(tg_[i].y - 1.0) < 1e-2) tg_[i].y = 1.0 + 0.04 * (i + 1);
    }

    double process(double pressureMod) noexcept {
        const double vib = vib_.next(prm_.vibRate, sr_);
        const double target = std::clamp(prm_.pressure + pressureMod, 0.0, 1.5);
        double pm = smooth_.process(target) * (1.0 + prm_.vibDepth * 0.35 * vib);
        pm = std::max(0.0, pm);
        const double w = turb_.white();

        double flowSound = 0.0;
        for (int i = 0; i < pr_.tongues; ++i) {
            Tongue& t = tg_[i];
            // slot opening: above the plate, through it, or below it
            const double below = -t.y - pr_.thickness;
            const double open = 0.06 + std::max(0.0, t.y) + std::max(0.0, below);
            // pressure across the slot, with the inertia of the incoming air
            const double a = t.inertia;
            const double c = pm + a * t.u;
            const double B = a * open;
            const double s = (-B + std::sqrt(B * B + 4.0 * std::fabs(c))) / 2.0;
            const double dp = (c >= 0.0 ? 1.0 : -1.0) * s * s;
            const double u = (c >= 0.0 ? 1.0 : -1.0) * open * s;
            // the tongue, a resonator pushed into the slot by the pressure drop
            const double acc = t.w * (t.w * (1.0 - t.y - pr_.drive * dp) - t.damp * t.v);
            t.v += acc / sr_;
            t.y += t.v / sr_;
            // the swing is bounded by the losses of the air around a large motion
            const double amp = std::fabs(t.y - 1.0 + pr_.drive * pm);
            if (amp > 1.6) t.v *= 1.0 - std::min(0.5, (amp - 1.6) * t.w / sr_ * 0.6);
            t.y = std::clamp(t.y, -4.0, 4.0);
            t.v = flushDenormal(t.v);
            const double du = (u - t.u) * sr_ / t.w;
            t.u = flushDenormal(u);
            const double hiss = 0.03 * prm_.noise * w * open * std::sqrt(pm);
            flowSound += pr_.mix[i] * (du + hiss);
        }

        double out = radLp_.process(flowSound);
        out = box2_.process(box1_.process(out));
        if (prm_.cup > 0.001) {
            const double closed = cupF_.process(toneLp_.process(out));
            out += (closed - out) * std::min(1.0, prm_.cup);
        }
        dc_ = flushDenormal(out - dcx_ + 0.995 * dc_);
        dcx_ = out;
        return dc_ * pr_.level * 0.13;
    }

private:
    struct Tongue {
        double y = 1.0, v = 0.0, u = 0.0;
        double w = 1000.0, damp = 0.02, inertia = 1.0;
    };

    void configure() noexcept {
        for (int i = 0; i < pr_.tongues; ++i) {
            const double cents = pr_.cents[i] * prm_.detune;
            const double nominal = std::clamp(prm_.freq * pr_.ratio[i] * std::pow(2.0, cents / 1200.0 + prm_.bend / 12.0),
                                              15.0, 0.12 * sr_);
            // high notes are pulled less: the update of the flow takes a larger part of their period
            const double f = nominal * std::pow(2.0, (pr_.pull - 940.0 * nominal / sr_) / 1200.0);
            Tongue& t = tg_[i];
            t.w = 2.0 * std::sin(kPi * f / sr_) * sr_;     // exact pitch with the explicit update
            t.damp = 1.0 / pr_.q;
            t.inertia = pr_.inertia * sr_ / (kTwoPi * f);
        }
        const double rad = std::min(0.45 * sr_, std::max(pr_.bright * (0.4 + 1.2 * prm_.bright), 2.0 * prm_.freq));
        radLp_.set(rad, sr_);
        box1_.set(pr_.f1, 3.0, pr_.g1, sr_);
        box2_.set(pr_.f2, 4.0, pr_.g2, sr_);
        const double c = std::clamp(prm_.cup, 0.0, 1.0);
        toneLp_.set(4000.0 - 2600.0 * c, sr_);
        cupF_.set(1500.0 - 1000.0 * c, 2.5, 12.0, sr_);
    }

    double sr_ = 44100.0;
    FreeReedPreset pr_ = freeReedPresets()[0];
    FreeReedParams prm_;
    std::array<Tongue, kMaxTongues> tg_{};
    Lowpass smooth_, radLp_, toneLp_;
    Peak box1_, box2_, cupF_;
    Turbulence turb_;
    Vibrato vib_;
    double dc_ = 0, dcx_ = 0;
};

}  // namespace gramsci::phys::wind
