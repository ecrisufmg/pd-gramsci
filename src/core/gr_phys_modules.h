#pragma once

/**
 * @file gr_phys_modules.h
 * @brief Pure C++17 real-time safe DSP modules for atomic gr.phys.* objects.
 *
 * No Pure Data dependencies (no m_pd.h). All classes avoid heap allocation in
 * audio-rate processing and flush denormals for steady-state stability.
 */

#include "gr_phys.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace gramsci::phys {

/**
 * Stochastic grain / impulse exciter with rate, duration, pitch/color, and jitter.
 */
struct GrainExciter {
    struct Grain {
        bool active = false;
        double phase = 0.0;
        double phaseInc = 0.0;
        double pos = 0.0;
        double invLen = 0.0;
        float amp = 0.0f;
        float color = 0.5f;
    };

    static constexpr int kMaxGrains = 16;

    double sr = 44100.0;
    float rate = 12.0f;       // Hz (grains per second)
    float durationMs = 15.0f; // ms
    float pitchHz = 440.0f;   // Hz
    float color = 0.5f;       // 0 = tonal sine, 1 = noise/impulse
    float jitter = 0.35f;     // 0..1 timing & pitch randomness
    float amp = 0.5f;         // output gain

    double countdown = 0.0;
    int nextVoice = 0;
    Rng rng;
    OnePole toneFilter;
    std::array<Grain, kMaxGrains> grains{};

    void prepare(double sampleRate, uint32_t seed = 0x6A1E0001u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        rng.seed(seed);
        toneFilter.reset();
        toneFilter.setLowpass(std::clamp(static_cast<double>(pitchHz) * 3.0, 80.0, 0.45 * sr), sr);
        reset();
    }

    void reset() noexcept {
        for (auto& g : grains) g.active = false;
        countdown = 0.0;
        toneFilter.reset();
    }

    void trigger(float gain = 1.0f) noexcept {
        int idx = -1;
        for (int i = 0; i < kMaxGrains; ++i) {
            if (!grains[i].active) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            idx = nextVoice;
            nextVoice = (nextVoice + 1) % kMaxGrains;
        }
        const float pitchScale = 1.0f + rng.bipolar() * jitter * 0.5f;
        const double f = std::clamp(static_cast<double>(pitchHz) * std::max(0.25f, pitchScale), 20.0, 0.45 * sr);
        const double lenSamples = std::max(4.0, (static_cast<double>(durationMs) * 0.001 * sr) *
                                                    (1.0 + rng.bipolar() * jitter * 0.35));
        Grain& g = grains[idx];
        g.active = true;
        g.phase = 0.0;
        g.phaseInc = kTwoPi * f / sr;
        g.pos = 0.0;
        g.invLen = 1.0 / lenSamples;
        g.amp = std::max(0.0f, gain * amp * (1.0f - 0.3f * jitter * rng.uniform01()));
        g.color = std::clamp(color, 0.0f, 1.0f);
    }

    float process(float rateMod = 0.0f) noexcept {
        const float effRate = std::max(0.0f, rate + rateMod);
        if (effRate > 0.0f) {
            countdown -= 1.0;
            if (countdown <= 0.0) {
                trigger(1.0f);
                const double basePeriod = sr / static_cast<double>(effRate);
                const double j = static_cast<double>(jitter) * rng.bipolar();
                countdown = std::max(1.0, basePeriod * (1.0 + 0.85 * j));
            }
        }

        float sum = 0.0f;
        for (auto& g : grains) {
            if (!g.active) continue;
            const double u = g.pos * g.invLen;
            if (u >= 1.0) {
                g.active = false;
                continue;
            }
            const float win = static_cast<float>(0.5 * (1.0 - std::cos(kTwoPi * u)));
            const float tonal = static_cast<float>(std::sin(g.phase));
            const float noise = rng.bipolar();
            sum += g.amp * win * ((1.0f - g.color) * tonal + g.color * noise);
            g.phase += g.phaseInc;
            if (g.phase >= kTwoPi) g.phase -= kTwoPi;
            g.pos += 1.0;
        }
        return flushDenormal(sum);
    }
};

/**
 * Filtered breath / turbulence noise exciter using an SVF bandpass/lowpass core.
 */
struct NoiseExciter {
    double sr = 44100.0;
    float cutoff = 1800.0f;
    float q = 1.0f;
    float level = 0.5f;
    float color = 0.5f; // 0 = white, 1 = pink

    PinkNoise pink;
    Rng white;
    double ic1eq = 0.0;
    double ic2eq = 0.0;
    double g = 0.1;
    double k = 1.0;
    double a1 = 0.0;
    double a2 = 0.0;
    double a3 = 0.0;

    void prepare(double sampleRate, uint32_t seed = 0x4015E001u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        pink.reset(seed);
        white.seed(seed ^ 0xA5A55A5Au);
        reset();
        updateCoeffs();
    }

    void reset() noexcept {
        ic1eq = 0.0;
        ic2eq = 0.0;
    }

    void updateCoeffs() noexcept {
        const double fc = std::clamp(static_cast<double>(cutoff), 20.0, 0.45 * sr);
        const double res = std::clamp(static_cast<double>(q), 0.25, 25.0);
        g = std::tan(kPi * fc / sr);
        k = 1.0 / res;
        a1 = 1.0 / (1.0 + g * (g + k));
        a2 = g * a1;
        a3 = g * a2;
    }

    float process(float mod = 0.0f) noexcept {
        const float w = white.bipolar();
        const float p = pink.next();
        const float src = ((1.0f - color) * w + color * p) * std::max(0.0f, level + mod);

        const double v3 = static_cast<double>(src) - ic2eq;
        const double v1 = a1 * ic1eq + a2 * v3;
        const double v2 = ic2eq + a2 * ic1eq + a3 * v3;
        ic1eq = flushDenormal(2.0 * v1 - ic1eq);
        ic2eq = flushDenormal(2.0 * v2 - ic2eq);
        return static_cast<float>(v1); // bandpass turbulence output
    }
};

/**
 * Nonlinear hysteretic hammer felt model: F(delta, delta_dot) = K * delta^p * (1 + alpha * delta_dot).
 */
struct HystereticHammer {
    double sr = 44100.0;
    float stiffness = 50.0f;  // K
    float exponent = 2.5f;    // p (felt ~2.2-3.5)
    float hysteresis = 0.15f; // alpha
    float offset = 0.0f;      // contact threshold
    float jitter = 0.0f;      // per-strike micro-variation (0..1)
    float feedback = 1.0f;    // bidirectional targetPos coupling scale (0..2)

    double prevDelta = 0.0;
    double relax = 0.0;
    double stringDisp = 0.0;
    double curStiff = 50.0;
    double curExp = 2.5;
    double curHyst = 0.15;
    double curOffset = 0.0;
    double curJitter = 0.0;
    double curFeedback = 1.0;
    double strikeStiffMul = 1.0;
    double strikeHystMul = 1.0;
    double paramAlpha = 0.0015;
    double fbAlpha = 0.2;
    bool configured = false;
    Rng rng;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        paramAlpha = 1.0 - std::exp(-1.0 / std::max(1.0, sr * 0.015));
        fbAlpha = 1.0 - std::exp(-2.0 * 3.14159265358979323846 * 1800.0 / sr);
        configured = false;
        reset();
    }

    void reset() noexcept {
        prevDelta = 0.0;
        relax = 0.0;
        stringDisp = 0.0;
        strikeStiffMul = 1.0;
        strikeHystMul = 1.0;
    }

    float process(float hammerPos, float targetPos = 0.0f) noexcept {
        if (!configured) {
            curStiff = static_cast<double>(stiffness);
            curExp = static_cast<double>(exponent);
            curHyst = static_cast<double>(hysteresis);
            curOffset = static_cast<double>(offset);
            curJitter = static_cast<double>(jitter);
            curFeedback = static_cast<double>(feedback);
            configured = true;
        } else {
            curStiff += paramAlpha * (static_cast<double>(stiffness) - curStiff);
            curExp += paramAlpha * (static_cast<double>(exponent) - curExp);
            curHyst += paramAlpha * (static_cast<double>(hysteresis) - curHyst);
            curOffset += paramAlpha * (static_cast<double>(offset) - curOffset);
            curJitter += paramAlpha * (static_cast<double>(jitter) - curJitter);
            curFeedback += paramAlpha * (static_cast<double>(feedback) - curFeedback);
        }

        stringDisp = flushDenormal(stringDisp + fbAlpha * (static_cast<double>(targetPos) - stringDisp));
        const double effTarget = stringDisp * std::clamp(curFeedback, 0.0, 2.0);
        const double hPos = static_cast<double>(hammerPos) - curOffset;
        // A retracted hammer (hPos <= 0) cannot be re-struck by negative string displacement
        const double delta = (hPos > 1e-6) ? std::max(0.0, hPos - effTarget) : 0.0;
        const double deltaDot = (delta - prevDelta) * sr;

        // Latch per-strike micro-variation at contact onset
        if (prevDelta <= 0.0 && delta > 0.0) {
            if (curJitter > 1e-6) {
                const double r1 = static_cast<double>(rng.bipolar());
                const double r2 = static_cast<double>(rng.bipolar());
                strikeStiffMul = 1.0 + curJitter * 0.14 * r1;
                strikeHystMul = 1.0 + curJitter * 0.20 * r2;
            } else {
                strikeStiffMul = 1.0;
                strikeHystMul = 1.0;
            }
        }
        prevDelta = delta;

        if (delta <= 0.0) {
            relax = flushDenormal(relax * 0.99);
            return 0.0f;
        }

        const double p = std::clamp(curExp, 0.5, 8.0);
        const double k = std::max(0.0, curStiff * strikeStiffMul);
        const double a = std::clamp(curHyst * strikeHystMul, 0.0, 4.5);
        const double base = k * std::pow(std::min(delta, 4.0), p);
        // Viscoelastic relaxation + C-infinity smooth velocity & hyperbolic clipping
        relax = flushDenormal(relax + 0.15 * (base - relax));
        const double rawVel = 1.0 + a * deltaDot * 0.001;
        const double velFactor = (rawVel > 0.0) ? (4.0 * std::tanh(rawVel / 4.0)) : 0.0;
        const double force = std::max(0.0, (0.75 * base + 0.25 * relax) * velFactor);
        constexpr double kLimit = 0.98;
        return static_cast<float>(kLimit * std::tanh(force / kLimit));
    }
};

/**
 * Bilateral plectrum mediator with spring deflection and breakingForce snap-back.
 */
struct BilateralPlectrum {
    double sr = 44100.0;
    float stiffness = 12.0f;
    float damping = 0.02f;
    float breakingForce = 0.6f;

    double disp = 0.0;
    double vel = 0.0;
    double kick = 0.0;      // displacement of the plectrum given by trigger(), applied for one sample
    bool snapped = false;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        reset();
    }

    void reset() noexcept {
        disp = 0.0;
        vel = 0.0;
        kick = 0.0;
        snapped = false;
    }

    // pushes the plectrum by `impulse` past the string: the force passes the breaking threshold and it snaps off
    void trigger(float impulse = 0.5f) noexcept {
        snapped = false;
        kick = static_cast<double>(impulse);
    }

    float process(float stringPos, float plectrumPos = 0.0f) noexcept {
        const double rel = static_cast<double>(plectrumPos - stringPos) + kick;
        kick = 0.0;
        const double k = std::max(0.0, static_cast<double>(stiffness));
        const double fb = std::max(0.01, static_cast<double>(breakingForce));

        if (!snapped) {
            disp = rel;
            const double f = k * disp;
            if (std::fabs(f) >= fb) {
                snapped = true;
                vel = -disp * 0.25 * sr;
            }
            return softLimit(static_cast<float>(f), 0.95f);
        }

        // Snap-back relaxation until relative displacement settles below hysteresis threshold
        const double dt = 1.0 / sr;
        const double damp = std::clamp(static_cast<double>(damping), 0.0001, 1.0);
        vel += (-k * 200.0 * disp - damp * 2000.0 * vel) * dt;
        disp = flushDenormal(disp + vel * dt);
        if (std::fabs(k * rel) < 0.2 * fb && std::fabs(disp) < 0.05) {
            snapped = false;
        }
        return softLimit(static_cast<float>(k * disp * 0.25), 0.95f);
    }
};

/**
 * Unilateral fingerboard / barrier contact with stiffness and damping.
 */
struct UnilateralContact {
    double sr = 44100.0;
    float stiffness = 40.0f;
    float damping = 0.05f;
    float offset = 0.0f; // barrier position

    double prevPen = 0.0;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        reset();
    }

    void reset() noexcept { prevPen = 0.0; }

    float process(float pos) noexcept {
        const double pen = static_cast<double>(pos - offset);
        const double penDot = (pen - prevPen) * sr;
        prevPen = pen;
        if (pen <= 0.0) return 0.0f;

        const double f = -(static_cast<double>(stiffness) * pen +
                           static_cast<double>(damping) * 0.001 * penDot);
        return softLimit(static_cast<float>(std::min(0.0, f)), 0.95f);
    }
};

/**
 * Discrete mass primitive: integrates input force -> velocity -> displacement.
 */
struct MassPrimitive {
    double sr = 44100.0;
    float mass = 0.01f;    // kg-scaled
    float damping = 0.5f;  // internal parasitic damping
    bool outputVel = false;

    double pos = 0.0;
    double vel = 0.0;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        reset();
    }

    void reset() noexcept {
        pos = 0.0;
        vel = 0.0;
    }

    float process(float force) noexcept {
        const double dt = 1.0 / sr;
        const double m = std::max(1e-5, static_cast<double>(mass));
        const double r = std::max(0.0, static_cast<double>(damping));
        const double acc = (static_cast<double>(force) - r * vel) / m;
        vel = flushDenormal(std::clamp(vel + acc * dt, -50.0, 50.0));
        pos = flushDenormal(std::clamp(pos * 0.9999 + vel * dt, -10.0, 10.0));
        return static_cast<float>(outputVel ? vel : pos);
    }
};

/**
 * Spring primitive supporting linear, stiffening (nonlin > 0), and softening (nonlin < 0).
 */
struct SpringPrimitive {
    double sr = 44100.0;
    float stiffness = 10.0f;
    float nonlinearity = 0.0f; // >0 stiffening, <0 softening, 0 linear
    float rest = 0.0f;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
    }

    void reset() noexcept {}

    float process(float disp) noexcept {
        const double x = static_cast<double>(disp - rest);
        const double k = std::max(0.0, static_cast<double>(stiffness));
        const double b = static_cast<double>(nonlinearity);
        double f = 0.0;
        if (b >= 0.0) {
            f = -k * x * (1.0 + b * x * x);
        } else {
            const double s = std::max(0.1, 1.0 / (1.0 - b * x * x));
            f = -k * x * s;
        }
        return softLimit(static_cast<float>(f), 0.98f);
    }
};

/**
 * Viscous / nonlinear damper primitive.
 */
struct DamperPrimitive {
    double sr = 44100.0;
    float damping = 0.5f;
    bool inputIsVelocity = true;

    double prevX = 0.0;
    OnePole derivLP;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        derivLP.setLowpass(std::min(8000.0, 0.35 * sr), sr);
        reset();
    }

    void reset() noexcept {
        prevX = 0.0;
        derivLP.reset();
    }

    float process(float in) noexcept {
        double v = static_cast<double>(in);
        if (!inputIsVelocity) {
            const double rawV = (static_cast<double>(in) - prevX) * sr * 0.001;
            prevX = static_cast<double>(in);
            v = static_cast<double>(derivLP.processLP(static_cast<float>(rawV)));
        }
        const double f = -std::max(0.0, static_cast<double>(damping)) * v;
        return softLimit(static_cast<float>(f), 0.98f);
    }
};

/**
 * Helmholtz / box cavity resonator with frequency, Q, and gain.
 */
struct CavityResonator {
    double sr = 44100.0;
    float freq = 180.0f;
    float q = 6.0f;
    float gain = 1.0f;

    double b0 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        reset();
        updateCoeffs();
    }

    void reset() noexcept { x1 = x2 = y1 = y2 = 0.0; }

    void updateCoeffs() noexcept {
        const double f = std::clamp(static_cast<double>(freq), 15.0, 0.45 * sr);
        const double res = std::clamp(static_cast<double>(q), 0.3, 100.0);
        const double w0 = kTwoPi * f / sr;
        const double alpha = std::sin(w0) / (2.0 * res);
        const double norm = 1.0 / (1.0 + alpha);
        b0 = (alpha * res * 0.25) * norm; // bounded resonant gain
        b2 = -b0;
        a1 = (-2.0 * std::cos(w0)) * norm;
        a2 = (1.0 - alpha) * norm;
    }

    float process(float in) noexcept {
        const double x = static_cast<double>(in);
        const double y = flushDenormal(b0 * x + b2 * x2 - a1 * y1 - a2 * y2);
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        return static_cast<float>(y * static_cast<double>(gain));
    }
};

/**
 * Magnetic / piezo pickup transducer with position comb/tilt filter and soft saturation.
 */
struct PickupTransducer {
    double sr = 44100.0;
    float position = 0.2f; // 0..1 pickup aperture/comb feel
    float tone = 4500.0f;  // Hz lowpass
    float drive = 1.2f;    // saturation drive
    float level = 1.0f;

    static constexpr int kMaxTap = 64;
    std::array<float, kMaxTap> tapBuf{};
    int writeIdx = 0;
    OnePole lp;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        lp.setLowpass(static_cast<double>(tone), sr);
        reset();
    }

    void reset() noexcept {
        tapBuf.fill(0.0f);
        writeIdx = 0;
        lp.reset();
    }

    float process(float in) noexcept {
        tapBuf[writeIdx] = in;
        const int tapDelay = std::clamp(static_cast<int>(position * 24.0f), 1, kMaxTap - 1);
        const int readIdx = (writeIdx - tapDelay + kMaxTap) % kMaxTap;
        const float comb = in - 0.45f * tapBuf[readIdx];
        writeIdx = (writeIdx + 1) % kMaxTap;

        const float filtered = lp.processLP(comb);
        const float driven = std::tanh(filtered * std::max(0.1f, drive));
        return flushDenormal(driven * level);
    }
};

/**
 * Electromagnetic / piezo actuator driver with gain, coil lowpass, and limiter.
 */
struct DriverTransducer {
    double sr = 44100.0;
    float gain = 1.0f;
    float cutoff = 6000.0f;
    float threshold = 0.85f;

    OnePole coilLP;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        coilLP.setLowpass(static_cast<double>(cutoff), sr);
        reset();
    }

    void reset() noexcept { coilLP.reset(); }

    float process(float in) noexcept {
        const float shaped = coilLP.processLP(in * gain);
        return softLimit(shaped, std::clamp(threshold, 0.1f, 0.99f));
    }
};

/**
 * Reactive / resistive sympathetic coupler across N channels (up to 16).
 */
struct SympatheticCoupler {
    static constexpr int kMaxChans = 16;

    double sr = 44100.0;
    float reactive = 0.25f;  // spring/allpass-like reactive coupling
    float resistive = 0.15f; // damping/lossy coupling
    float cutoff = 2800.0f;  // coupling bridge lowpass

    OnePole bridgeLP;
    float zReact = 0.0f;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        bridgeLP.setLowpass(static_cast<double>(cutoff), sr);
        reset();
    }

    void reset() noexcept {
        bridgeLP.reset();
        zReact = 0.0f;
    }

    void processBlock(const float* const* ins, float* const* outs, int nch, int n) noexcept {
        const int ch = std::clamp(nch, 1, kMaxChans);
        const float invN = 1.0f / static_cast<float>(ch);
        for (int i = 0; i < n; ++i) {
            float sum = 0.0f;
            for (int c = 0; c < ch; ++c) sum += ins[c][i];
            const float mean = sum * invN;
            const float lp = bridgeLP.processLP(mean);
            // Simple first-order allpass reactive phase shift
            const float react = flushDenormal(0.5f * (lp - zReact) + zReact * 0.5f);
            zReact = lp;
            const float bus = resistive * lp + reactive * react;
            for (int c = 0; c < ch; ++c) {
                outs[c][i] = softLimit(ins[c][i] + (bus - resistive * ins[c][i] * 0.25f), 0.98f);
            }
        }
    }
};

/**
 * Vowel / formant filter bank (3 parallel BPF formants with vowel morph 0..4).
 */
struct FormantShaper {
    double sr = 44100.0;
    float vowel = 0.0f;  // 0=a, 1=e, 2=i, 3=o, 4=u
    float shift = 1.0f;  // frequency multiplier
    float qScale = 1.0f;
    float mix = 1.0f;

    std::array<BiquadBPF, 3> filters{};

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        reset();
        updateCoeffs();
    }

    void reset() noexcept {
        for (auto& f : filters) f.reset();
    }

    void updateCoeffs() noexcept {
        // {F1, F2, F3} in Hz for a, e, i, o, u
        static constexpr float kTable[5][3] = {
            {730.0f, 1090.0f, 2440.0f}, // a
            {530.0f, 1840.0f, 2480.0f}, // e
            {270.0f, 2290.0f, 3010.0f}, // i
            {570.0f, 840.0f, 2410.0f},  // o
            {300.0f, 870.0f, 2240.0f}   // u
        };
        static constexpr float kQ[3] = {8.0f, 10.0f, 12.0f};
        const float v = std::clamp(vowel, 0.0f, 4.0f);
        const int i0 = std::min(3, static_cast<int>(v));
        const int i1 = i0 + 1;
        const float frac = v - static_cast<float>(i0);
        const float sh = std::clamp(shift, 0.25f, 4.0f);
        const float qs = std::clamp(qScale, 0.2f, 4.0f);

        for (int k = 0; k < 3; ++k) {
            const float f = (kTable[i0][k] + frac * (kTable[i1][k] - kTable[i0][k])) * sh;
            filters[k].setBandpass(static_cast<double>(f), static_cast<double>(kQ[k] * qs), sr);
        }
    }

    float process(float in) noexcept {
        const float f0 = filters[0].process(in);
        const float f1 = filters[1].process(in) * 0.7f;
        const float f2 = filters[2].process(in) * 0.45f;
        const float wet = (f0 + f1 + f2) * 1.4f;
        const float m = std::clamp(mix, 0.0f, 1.0f);
        return flushDenormal((1.0f - m) * in + m * wet);
    }
};

/**
 * Physical AR / ADSR envelope shaper.
 */
struct EnvShaper {
    enum class Stage { Idle, Attack, Decay, Sustain, Release };

    double sr = 44100.0;
    float attackMs = 5.0f;
    float decayMs = 80.0f;
    float sustain = 0.7f;
    float releaseMs = 150.0f;

    Stage stage = Stage::Idle;
    double env = 0.0;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        reset();
    }

    void reset() noexcept {
        stage = Stage::Idle;
        env = 0.0;
    }

    void gate(bool on) noexcept {
        if (on) stage = Stage::Attack;
        else if (stage != Stage::Idle) stage = Stage::Release;
    }

    void trigger() noexcept { stage = Stage::Attack; }

    float nextEnv() noexcept {
        auto coeff = [&](float ms) {
            const double sec = std::max(0.0005, static_cast<double>(ms) * 0.001);
            return 1.0 - std::exp(-1.0 / (sec * sr));
        };
        switch (stage) {
            case Stage::Idle:
                env = 0.0;
                break;
            case Stage::Attack:
                env += coeff(attackMs) * (1.02 - env);
                if (env >= 1.0) {
                    env = 1.0;
                    stage = Stage::Decay;
                }
                break;
            case Stage::Decay: {
                const double sus = std::clamp(static_cast<double>(sustain), 0.0, 1.0);
                env += coeff(decayMs) * (sus - env);
                if (std::fabs(env - sus) < 1e-4) {
                    env = sus;
                    stage = (sus > 0.0) ? Stage::Sustain : Stage::Idle;
                }
                break;
            }
            case Stage::Sustain:
                env = std::clamp(static_cast<double>(sustain), 0.0, 1.0);
                break;
            case Stage::Release:
                env += coeff(releaseMs) * (0.0 - env);
                if (env < 1e-5) {
                    env = 0.0;
                    stage = Stage::Idle;
                }
                break;
        }
        env = flushDenormal(env);
        return static_cast<float>(env);
    }

    float process(float in = 1.0f) noexcept { return in * nextEnv(); }
};

/**
 * Woodwind tonehole shunt admittance filter (continuous open 0..1).
 */
struct ToneholeControl {
    double sr = 44100.0;
    float open = 0.0f;     // 0 = closed, 1 = open
    float cutoff = 1200.0f;
    float strength = 0.7f;

    OnePole shuntLP;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        shuntLP.setLowpass(static_cast<double>(cutoff), sr);
        reset();
    }

    void reset() noexcept { shuntLP.reset(); }

    float process(float in) noexcept {
        const float lp = shuntLP.processLP(in);
        const float hp = in - lp;
        const float o = std::clamp(open, 0.0f, 1.0f);
        const float s = std::clamp(strength, 0.0f, 1.0f);
        // Open tonehole vents low frequencies (high-pass reflection/shunt)
        return flushDenormal((1.0f - o * s) * in + (o * s) * hp);
    }
};

/**
 * Leaky valve / register switch control.
 */
struct ValveControl {
    double sr = 44100.0;
    float open = 0.0f;   // 0 = closed, 1 = engaged/open
    float leak = 0.05f;  // 0..1 air/acoustic leakage
    float cutoff = 900.0f;

    OnePole ventLP;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        ventLP.setLowpass(static_cast<double>(cutoff), sr);
        reset();
    }

    void reset() noexcept { ventLP.reset(); }

    float process(float in) noexcept {
        const float hp = in - ventLP.processLP(in);
        const float o = std::clamp(open, 0.0f, 1.0f);
        const float lk = std::clamp(leak, 0.0f, 1.0f);
        const float vented = (1.0f - lk) * in + lk * hp;
        return flushDenormal((1.0f - o) * vented + o * hp);
    }
};

/**
 * Bridge / sordino mute accessory (lowpass + damping + notch coloration).
 */
struct MuteAccessory {
    double sr = 44100.0;
    float amount = 0.5f;  // 0 = unmuted, 1 = full mute
    float cutoff = 1100.0f;

    OnePole lp1;
    OnePole lp2;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        updateCoeffs();
        reset();
    }

    void reset() noexcept {
        lp1.reset();
        lp2.reset();
    }

    void updateCoeffs() noexcept {
        lp1.setLowpass(static_cast<double>(cutoff), sr);
        lp2.setLowpass(static_cast<double>(cutoff) * 1.4, sr);
    }

    float process(float in) noexcept {
        const float m = std::clamp(amount, 0.0f, 1.0f);
        const float damped = lp2.processLP(lp1.processLP(in)) * (1.0f - 0.45f * m);
        return flushDenormal((1.0f - m) * in + m * damped);
    }
};

/**
 * Dynamic felt damper accessory for note-off and sustain pedal modeling.
 */
struct DamperAccessory {
    double sr = 44100.0;
    float state = 0.0f;    // 0 = open/lifted, 1 = pressed/damped
    float timeMs = 35.0f;  // smooth actuation ramp time (ms)
    float cutoff = 650.0f; // HF damping cutoff when engaged (Hz)
    float felt = 0.2f;     // nonlinear felt contact on engagement (0..1)

    double curState = 0.0;
    double rampAlpha = 0.001;
    double liftAlpha = 0.015;
    OnePole lp1;
    OnePole lp2;

    void prepare(double sampleRate) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        updateCoeffs();
        reset();
    }

    void reset() noexcept {
        curState = static_cast<double>(std::clamp(state, 0.0f, 1.0f));
        lp1.reset();
        lp2.reset();
    }

    void updateCoeffs() noexcept {
        const double tSec = std::max(0.002, static_cast<double>(timeMs) * 0.001);
        rampAlpha = 1.0 - std::exp(-1.0 / std::max(1.0, sr * tSec));
        liftAlpha = 1.0 - std::exp(-1.0 / std::max(1.0, sr * 0.0015));
        lp1.setLowpass(static_cast<double>(cutoff), sr);
        lp2.setLowpass(static_cast<double>(cutoff) * 1.5, sr);
    }

    float process(float in) noexcept {
        const double target = static_cast<double>(std::clamp(state, 0.0f, 1.0f));
        const double a = (target < curState) ? liftAlpha : rampAlpha;
        curState += a * (target - curState);
        const float d = static_cast<float>(curState);
        if (d < 1e-5f) {
            lp1.processLP(in);
            lp2.processLP(in);
            return in;
        }
        const float lp = lp2.processLP(lp1.processLP(in));
        // Nonlinear felt chatter/compression during damper contact transition
        const float fAmt = std::clamp(felt, 0.0f, 1.0f);
        const float contactEnv = 4.0f * d * (1.0f - d);
        const float feltColor = (fAmt > 1e-5f && contactEnv > 1e-4f)
                                    ? contactEnv * fAmt * (softLimit(in * (1.0f + 2.5f * fAmt), 0.45f) - in) * 0.35f
                                    : 0.0f;
        const float shaped = (1.0f - d) * in + d * lp + feltColor;
        const float amp = std::pow(std::max(0.0f, 1.0f - d), 1.45f);
        return flushDenormal(shaped * amp);
    }
};

/**
 * Prepared-string / plate rattle and buzz accessory.
 */
struct PrepAccessory {
    double sr = 44100.0;
    float amount = 0.4f;
    float threshold = 0.08f;
    float buzzFreq = 650.0f;
    float q = 4.5f;

    BiquadBPF buzzRes;
    Rng rng;

    void prepare(double sampleRate, uint32_t seed = 0xBEEF0001u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        rng.seed(seed);
        updateCoeffs();
        reset();
    }

    void reset() noexcept { buzzRes.reset(); }

    void updateCoeffs() noexcept {
        buzzRes.setBandpass(static_cast<double>(buzzFreq), static_cast<double>(q), sr);
    }

    float process(float in) noexcept {
        const float thr = std::max(0.001f, threshold);
        const float ax = std::fabs(in);
        float rattle = 0.0f;
        if (ax > thr) {
            const float excess = (ax - thr) * (1.0f + 0.25f * rng.bipolar());
            rattle = (in >= 0.0f ? 1.0f : -1.0f) * excess;
        }
        const float buzz = buzzRes.process(rattle);
        return softLimit(in + std::clamp(amount, 0.0f, 2.0f) * (0.6f * buzz + 0.4f * rattle), 0.96f);
    }
};

} // namespace gramsci::phys
