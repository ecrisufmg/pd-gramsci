#pragma once

/**
 * @file gr_phys.h
 * @brief Shared DSP primitives for physical modeling objects (gr.phys.*).
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace gramsci::phys {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 6.28318530717958647692;
constexpr double kLn1000 = 6.90775527898213705205;

inline float flushDenormal(float x) noexcept {
    return (std::fabs(x) < 1e-24f) ? 0.0f : x;
}

inline double flushDenormal(double x) noexcept {
    return (std::fabs(x) < 1e-30) ? 0.0 : x;
}

inline float softLimit(float x, float threshold = 0.9f) noexcept {
    const float ax = std::fabs(x);
    if (ax <= threshold) return x;
    const float over = ax - threshold;
    const float span = 1.0f - threshold;
    const float compressed = threshold + span * std::tanh(over / std::max(span, 1e-4f));
    return (x >= 0.0f) ? compressed : -compressed;
}

/**
 * Deterministic xorshift32 PRNG for reproducible modal spreads and contact noise.
 */
struct Rng {
    uint32_t state = 0x9E3779B9u;

    void seed(uint32_t s) noexcept {
        state = (s == 0u) ? 0x9E3779B9u : s;
    }

    uint32_t nextU32() noexcept {
        uint32_t x = state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        state = x;
        return x;
    }

    // Uniform in [0, 1)
    float uniform01() noexcept {
        return static_cast<float>(nextU32() >> 8) * (1.0f / 16777216.0f);
    }

    // Uniform in [-1, 1)
    float bipolar() noexcept {
        return 2.0f * uniform01() - 1.0f;
    }

    // Uniform in [lo, hi]
    float range(float lo, float hi) noexcept {
        return lo + (hi - lo) * uniform01();
    }
};

/**
 * Pink-ish noise generator (Paul Kellet's 3-pole approximation) for mallet transients.
 */
struct PinkNoise {
    Rng rng;
    float b0 = 0.0f, b1 = 0.0f, b2 = 0.0f;

    void reset(uint32_t s = 0x12345678u) noexcept {
        rng.seed(s);
        b0 = b1 = b2 = 0.0f;
    }

    float next() noexcept {
        const float white = rng.bipolar();
        b0 = 0.99765f * b0 + white * 0.0990460f;
        b1 = 0.96300f * b1 + white * 0.2965164f;
        b2 = 0.57000f * b2 + white * 1.0526913f;
        return (b0 + b1 + b2 + white * 0.1848f) * 0.22f;
    }
};

/**
 * Simple one-pole lowpass / highpass filter.
 */
struct OnePole {
    float z1 = 0.0f;
    float a0 = 1.0f;
    float b1 = 0.0f;

    void reset() noexcept { z1 = 0.0f; }

    void setLowpass(double cutoffHz, double sr) noexcept {
        const double fc = std::clamp(cutoffHz, 5.0, 0.45 * sr);
        const double x = std::exp(-kTwoPi * fc / sr);
        a0 = static_cast<float>(1.0 - x);
        b1 = static_cast<float>(x);
    }

    float processLP(float x) noexcept {
        z1 = flushDenormal(a0 * x + b1 * z1);
        return z1;
    }

    float processHP(float x) noexcept {
        return x - processLP(x);
    }
};

/**
 * Constant-gain biquad bandpass filter for mallet wood/contact resonance.
 */
struct BiquadBPF {
    float b0 = 0.0f, b2 = 0.0f;
    float a1 = 0.0f, a2 = 0.0f;
    float x1 = 0.0f, x2 = 0.0f;
    float y1 = 0.0f, y2 = 0.0f;

    void reset() noexcept {
        x1 = x2 = y1 = y2 = 0.0f;
    }

    void setBandpass(double freqHz, double q, double sr) noexcept {
        const double f = std::clamp(freqHz, 10.0, 0.45 * sr);
        const double w0 = kTwoPi * f / sr;
        const double alpha = std::sin(w0) / (2.0 * std::max(q, 0.1));
        const double norm = 1.0 / (1.0 + alpha);
        b0 = static_cast<float>(alpha * norm);
        b2 = static_cast<float>(-alpha * norm);
        a1 = static_cast<float>((-2.0 * std::cos(w0)) * norm);
        a2 = static_cast<float>((1.0 - alpha) * norm);
    }

    float process(float x) noexcept {
        const float y = flushDenormal(b0 * x + b2 * x2 - a1 * y1 - a2 * y2);
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        return y;
    }
};

/**
 * Second-order modal resonator with exact unit-peak impulse response
 * y[n] = gain * sin(w) * x[n] + 2*R*cos(w) * y[n-1] - R^2 * y[n-2].
 * Stable for all frequencies in (0, 0.49 * sr) and decay times > 0.
 */
struct ModalResonator {
    double a1 = 0.0;
    double a2 = 0.0;
    double b0 = 0.0;
    double y1 = 0.0;
    double y2 = 0.0;
    bool active = false;

    void reset() noexcept {
        y1 = 0.0;
        y2 = 0.0;
    }

    void configure(double freqHz, double decaySec, double gain, double sr) noexcept {
        if (sr <= 0.0 || freqHz <= 1.0 || freqHz >= 0.48 * sr || decaySec <= 1e-5 || gain == 0.0) {
            active = false;
            b0 = 0.0;
            return;
        }
        active = true;
        const double w = kTwoPi * freqHz / sr;
        const double r = std::exp(-kLn1000 / (decaySec * sr));
        a1 = 2.0 * r * std::cos(w);
        a2 = r * r;
        b0 = gain * std::sin(w);
    }

    float process(float x) noexcept {
        if (!active) return 0.0f;
        const double y = flushDenormal(b0 * static_cast<double>(x) + a1 * y1 - a2 * y2);
        y2 = y1;
        y1 = y;
        return static_cast<float>(y);
    }
};

/**
 * Polyphonic-friendly mallet impact voice.
 * Continuously interpolates hardness in [0, 2]:
 *   0.0 = felt (soft, 12 ms pulse + lowpassed pink noise)
 *   1.0 = wood (medium, 2.5 ms pulse + bandpassed transient around 2400 Hz)
 *   2.0 = metal (hard, 0.6 ms impulse + highpassed transient > 3000 Hz)
 */
struct MalletVoice {
    bool active = false;
    double t = 0.0;
    double dt = 0.0;
    float amp = 1.0f;
    float hardness = 1.5f;
    float noiseAmount = 1.0f;
    float contactMs = 0.0f;

    PinkNoise pink;
    Rng whiteRng;
    OnePole softLP;
    OnePole metalHP;
    BiquadBPF woodBP;

    void init(double sr, uint32_t seed) noexcept {
        dt = (sr > 0.0) ? (1.0 / sr) : (1.0 / 44100.0);
        pink.reset(seed);
        whiteRng.seed(seed ^ 0xA5A5A5A5u);
        softLP.reset();
        softLP.setLowpass(900.0, sr);
        metalHP.reset();
        metalHP.setLowpass(3000.0, sr);
        woodBP.reset();
        woodBP.setBandpass(2400.0, 1.0 / 0.35, sr);
    }

    void trigger(float newAmp, float newHardness, float newNoise, double sr, float newContactMs = 0.0f) noexcept {
        init(sr, whiteRng.nextU32() + 1u);
        active = true;
        t = 0.0;
        amp = newAmp;
        hardness = std::clamp(newHardness, 0.0f, 2.0f);
        noiseAmount = std::clamp(newNoise, 0.0f, 2.0f);
        contactMs = (newContactMs > 0.0f) ? std::clamp(newContactMs, 0.15f, 60.0f) : 0.0f;
    }

    static float percEnv(double time, double atk, double rel) noexcept {
        if (time < 0.0 || time > atk + rel) return 0.0f;
        if (time < atk) {
            return (atk > 0.0) ? static_cast<float>(time / atk) : 1.0f;
        }
        const double u = (time - atk) / std::max(rel, 1e-6);
        return static_cast<float>(std::exp(-6.907755 * u));
    }

    static float sinePulse(double time, double dur) noexcept {
        if (time < 0.0 || time >= dur || dur <= 0.0) return 0.0f;
        return static_cast<float>(std::sin(kPi * time / dur));
    }

    float nextSample() noexcept {
        if (!active) return 0.0f;

        const float w = whiteRng.bipolar();
        const float p = pink.next();

        const double baseDur = (contactMs > 0.0f) ? (static_cast<double>(contactMs) * 0.001) : 0.0;
        const double softDur = (baseDur > 0.0) ? baseDur : 0.012;
        const double woodDur = (baseDur > 0.0) ? (baseDur * 0.65) : 0.0025;
        const double metalDur = (baseDur > 0.0) ? (baseDur * 0.35) : 0.0006;

        // Soft (felt): 0.0
        const float softPulse = sinePulse(t, softDur);
        const float softNoise = p * 0.35f * percEnv(t, softDur * 0.15, softDur);
        const float soft = softLP.processLP(softPulse + noiseAmount * softNoise);

        // Wood: 1.0
        const float woodPulse = sinePulse(t, woodDur) * 0.8f;
        const float woodNoise = woodBP.process(w * 0.8f) * percEnv(t, woodDur * 0.15, woodDur * 1.4);
        const float wood = woodPulse + noiseAmount * woodNoise;

        // Metal: 2.0
        const float metalPulse = percEnv(t, metalDur * 0.08, metalDur) * 0.9f;
        const float metalNoise = metalHP.processHP(w * 0.6f) * percEnv(t, metalDur * 0.15, metalDur * 2.5);
        const float metal = metalPulse + noiseAmount * metalNoise;

        float out = 0.0f;
        if (hardness <= 1.0f) {
            out = soft + hardness * (wood - soft);
        } else {
            const float u = hardness - 1.0f;
            out = wood + u * (metal - wood);
        }

        t += dt;
        // Stop once the pulse and filter tail have decayed
        const double stopTime = std::max(0.025, softDur * 2.2);
        if (t > stopTime) {
            active = false;
        }

        return softLimit(out * amp * 0.38f, 0.9f);
    }
};

/**
 * Plucked-string / plectrum excitation voice.
 * Produces a finite-duration raised-cosine displacement pulse plus
 * a short brightness-filtered pick transient.
 */
struct PluckVoice {
    bool active = false;
    double t = 0.0;
    double dt = 0.0;
    double dur = 0.004;
    float amp = 1.0f;
    float bright = 0.6f;

    Rng rng;
    OnePole toneLP;

    void init(double sr, uint32_t seed) noexcept {
        dt = (sr > 0.0) ? (1.0 / sr) : (1.0 / 44100.0);
        rng.seed(seed);
        toneLP.reset();
        toneLP.setLowpass(1200.0 + 7000.0 * static_cast<double>(bright), sr);
    }

    void trigger(float newAmp, float widthMs, float newBright, double sr) noexcept {
        bright = std::clamp(newBright, 0.0f, 1.0f);
        dur = std::clamp(static_cast<double>(widthMs) * 0.001, 0.0004, 0.03);
        init(sr, rng.nextU32() + 1u);
        active = true;
        t = 0.0;
        amp = newAmp;
    }

    float nextSample() noexcept {
        if (!active) return 0.0f;
        const double u = t / dur;
        float out = 0.0f;
        if (u < 1.0) {
            // Raised-cosine pulse (zero-mean-like derivative feel when filtered)
            const float pulse = 0.5f * (1.0f - static_cast<float>(std::cos(kTwoPi * u)));
            const float click = rng.bipolar() * 0.25f * bright * (1.0f - static_cast<float>(u));
            out = toneLP.processLP(pulse + click);
        }
        t += dt;
        if (t > dur + 0.006) {
            active = false;
        }
        return out * amp;
    }
};

/**
 * Continuous stick-slip friction bow exciter.
 * Uses a smooth velocity gate and DC-blocking highpass so starting and
 * stopping the bow produces a clean swell/fade without step transients.
 */
struct BowExciter {
    OnePole velSmooth;
    OnePole pressSmooth;
    OnePole rosinLP;
    OnePole rosinHP;
    Rng rng;

    double sr = 44100.0;
    float curVel = 0.0f;
    float curPress = 0.5f;
    float contactDisp = 0.0f;
    float slipThresh = 0.02f;
    bool sticking = true;
    float dcX1 = 0.0f;
    float dcY1 = 0.0f;

    void setSmoothMs(double smoothMs) noexcept {
        const double ms = std::clamp(smoothMs, 1.0, 250.0);
        const double fc = 1000.0 / (kTwoPi * ms);
        velSmooth.setLowpass(fc, sr);
        pressSmooth.setLowpass(fc, sr);
    }

    void init(double sampleRate, double smoothMs = 25.0, uint32_t seed = 0x51A7BEEFu) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        rng.seed(seed);
        velSmooth.reset();
        pressSmooth.reset();
        setSmoothMs(smoothMs);
        rosinLP.reset();
        rosinLP.setLowpass(2400.0, sr);
        rosinHP.reset();
        rosinHP.setLowpass(90.0, sr);
        contactDisp = 0.0f;
        slipThresh = 0.02f;
        sticking = true;
        dcX1 = 0.0f;
        dcY1 = 0.0f;
    }

    float process(float targetVel, float targetPress, float vResonator, float slope, float noiseAmt,
                  float blend = -1.0f) noexcept {
        curVel = velSmooth.processLP(targetVel);
        curPress = pressSmooth.processLP(std::max(0.0f, targetPress));

        const float absVel = std::fabs(curVel);
        const float velScale = std::clamp(absVel * 2.0f, 0.0f, 1.0f);
        if (velScale <= 1e-5f || curPress <= 1e-5f) {
            contactDisp = flushDenormal(contactDisp * 0.995f);
            sticking = true;
            dcX1 = 0.0f;
            dcY1 = flushDenormal(dcY1 * 0.99f);
            return 0.0f;
        }

        const float dt = 1.0f / static_cast<float>(sr);
        // Stick-slip contact relaxation oscillator:
        // blend < 0 (auto): pressure drives transition from rosin (<0.8) to creak (>1.0).
        // blend in [0, 1]: explicit continuous transition from rosin (0) to creak (1).
        const float kScale = 3.0f + std::max(0.5f, slope) * 0.6f;
        const float jitter = rng.uniform01();
        float snapGrain = 0.0f;

        if (sticking) {
            contactDisp += (curVel - vResonator) * kScale * dt;
            if (std::fabs(contactDisp) >= slipThresh) {
                sticking = false;
            }
        } else {
            const float prev = contactDisp;
            const float slipDecay = std::exp(-static_cast<double>(dt) * (2800.0 + 1200.0 * jitter));
            contactDisp = flushDenormal(contactDisp * static_cast<float>(slipDecay));
            snapGrain = (prev - contactDisp) * 5.0f;

            if (std::fabs(contactDisp) <= slipThresh * (0.12f + 0.12f * jitter)) {
                sticking = true;
                const float irreg = 0.25f + 1.5f * rng.uniform01();
                const float pressCurve = std::pow(curPress, 2.0f);
                slipThresh = std::max(0.0012f, pressCurve * 0.055f * irreg);
            }
        }

        const float rosinNoise = rosinHP.processHP(rosinLP.processLP(rng.bipolar())) * noiseAmt;
        const float overPress = (blend >= 0.0f)
                                    ? std::clamp(blend, 0.0f, 1.0f)
                                    : std::clamp((curPress - 0.8f) / 1.2f, 0.0f, 1.0f);
        const float continuous = rosinNoise * (0.06f * (1.0f - 0.85f * overPress)) * velScale * curPress;
        const float grainBurst = snapGrain * (0.18f + 0.82f * overPress) * std::min(1.5f, curPress) * (0.7f + 0.3f * rosinNoise);

        const float raw = grainBurst + continuous;
        const float ac = flushDenormal(raw - dcX1 + 0.992f * dcY1);
        dcX1 = raw;
        dcY1 = ac;
        return softLimit(ac, 0.95f);
    }
};

/**
 * First-order C1/C3 loop loss filter (DC loss + frequency-dependent high-frequency rolloff).
 */
struct LossFilterC1C3 {
    float g = 0.995f;
    float a = 0.2f;
    float z1 = 0.0f;

    void reset() noexcept { z1 = 0.0f; }

    void configure(double delaySamples, double decaySec, double hfDamp, double sr) noexcept {
        if (sr <= 0.0 || decaySec <= 1e-4) {
            g = 0.0f;
            a = 0.0f;
            return;
        }
        const double loopSec = std::max(delaySamples, 1.0) / sr;
        g = static_cast<float>(std::clamp(std::exp(-kLn1000 * loopSec / decaySec), 0.0, 0.99995));
        a = static_cast<float>(std::clamp(0.05 + 0.42 * hfDamp, 0.0, 0.85));
    }

    float process(float x) noexcept {
        const float y = flushDenormal((1.0f - a) * x + a * z1);
        z1 = y;
        return y * g;
    }
};

/**
 * 8-line Householder FDN with per-line C1/C3 loss filters for resonant bodies and soundboards.
 */
struct BodyFDN {
    static constexpr int kLines = 8;
    static constexpr int kMaxDelay = 8192;

    std::array<std::array<float, kMaxDelay>, kLines> buf{};
    std::array<int, kLines> writeIdx{};
    std::array<int, kLines> delayLen{};
    std::array<LossFilterC1C3, kLines> loss{};
    double sr = 44100.0;

    static constexpr std::array<int, kLines> kBasePrimes = {
        113, 151, 197, 241, 293, 353, 419, 491
    };

    void reset() noexcept {
        for (int i = 0; i < kLines; ++i) {
            buf[i].fill(0.0f);
            writeIdx[i] = 0;
            loss[i].reset();
        }
    }

    void configure(double sampleRate, double size, double decaySec, double hfDamp) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        const double scale = std::clamp(size, 0.15, 6.0) * (sr / 44100.0);
        for (int i = 0; i < kLines; ++i) {
            const int d = std::clamp(static_cast<int>(std::round(kBasePrimes[i] * scale)), 8, kMaxDelay - 2);
            delayLen[i] = d;
            loss[i].configure(static_cast<double>(d), decaySec, hfDamp, sr);
        }
    }

    void processSample(float inL, float inR, float& outL, float& outR) noexcept {
        std::array<float, kLines> tap;
        processTaps(inL, inR, tap);
        outL = 0.25f * (tap[0] + tap[2] + tap[4] + tap[6]);
        outR = 0.25f * (tap[1] + tap[3] + tap[5] + tap[7]);
    }

    // One step; hands back the output of each of the 8 lines (the even lines are the left side, the odd the right)
    void processTaps(float inL, float inR, std::array<float, kLines>& tap) noexcept {
        float sum = 0.0f;
        for (int i = 0; i < kLines; ++i) {
            int rIdx = writeIdx[i] - delayLen[i];
            if (rIdx < 0) rIdx += kMaxDelay;
            const float y = loss[i].process(buf[i][rIdx]);
            tap[i] = y;
            sum += y;
        }

        // Householder reflection: y_i = tap_i - (2/N) * sum(tap)
        const float feedback = sum * (2.0f / static_cast<float>(kLines));
        for (int i = 0; i < kLines; ++i) {
            const float inp = ((i & 1) == 0) ? inL : inR;
            buf[i][writeIdx[i]] = flushDenormal(inp * 0.35f + (tap[i] - feedback));
            writeIdx[i] = (writeIdx[i] + 1) % kMaxDelay;
        }
    }
};

/**
 * 3rd-order Lagrange fractional delay line for digital waveguides.
 */
struct FracDelayLagrange3 {
    static constexpr int kMaxSize = 8192;
    std::array<float, kMaxSize> buf{};
    int writeIdx = 0;

    void reset() noexcept {
        buf.fill(0.0f);
        writeIdx = 0;
    }

    void push(float x) noexcept {
        buf[writeIdx] = flushDenormal(x);
        writeIdx = (writeIdx + 1) & (kMaxSize - 1);
    }

    float read(double delaySamples) const noexcept {
        const double d = std::clamp(delaySamples, 1.0, static_cast<double>(kMaxSize - 4));
        const int i0 = static_cast<int>(std::floor(d));
        const float f = static_cast<float>(d - static_cast<double>(i0));

        const int idx0 = (writeIdx - i0) & (kMaxSize - 1);
        const int idx1 = (idx0 - 1) & (kMaxSize - 1);
        const int idx2 = (idx0 - 2) & (kMaxSize - 1);
        const int idx3 = (idx0 - 3) & (kMaxSize - 1);

        const float y0 = buf[idx0];
        const float y1 = buf[idx1];
        const float y2 = buf[idx2];
        const float y3 = buf[idx3];

        // 4-point Lagrange interpolation around f in [0, 1)
        const float c0 = -f * (f - 1.0f) * (f - 2.0f) * (1.0f / 6.0f);
        const float c1 = (f + 1.0f) * (f - 1.0f) * (f - 2.0f) * 0.5f;
        const float c2 = -(f + 1.0f) * f * (f - 2.0f) * 0.5f;
        const float c3 = (f + 1.0f) * f * (f - 1.0f) * (1.0f / 6.0f);
        return c0 * y0 + c1 * y1 + c2 * y2 + c3 * y3;
    }
};

/**
 * First-order allpass cascade for string stiffness dispersion.
 */
struct DispersionAllpass {
    static constexpr int kStages = 4;
    std::array<float, kStages> z1{};
    float coeff = 0.0f;

    void reset() noexcept { z1.fill(0.0f); }

    void setStiffness(double stiff) noexcept {
        coeff = static_cast<float>(std::clamp(stiff * 0.45, 0.0, 0.72));
    }

    float process(float x) noexcept {
        if (coeff <= 1e-5f) return x;
        float s = x;
        for (int i = 0; i < kStages; ++i) {
            const float y = flushDenormal(-coeff * s + z1[i]);
            z1[i] = flushDenormal(s + coeff * y);
            s = y;
        }
        return s;
    }

    double phaseDelayAt(double freqHz, double sr) const noexcept {
        if (coeff <= 1e-5f || sr <= 0.0) return 0.0;
        const double w = kTwoPi * std::clamp(freqHz, 10.0, 0.45 * sr) / sr;
        const double a = static_cast<double>(coeff);
        const double num = (1.0 - a * a) * std::sin(w);
        const double den = (1.0 + a * a) * std::cos(w) - 2.0 * a;
        const double phase = std::atan2(num, den);
        return static_cast<double>(kStages) * (phase / w);
    }
};

/**
 * 2-port Kelly-Lochbaum scattering junction.
 */
struct ScatteringJunction2 {
    float k = 0.0f;

    void setImpedanceRatio(float zRatio) noexcept {
        const float zr = std::max(0.001f, zRatio);
        k = (1.0f - zr) / (1.0f + zr);
    }

    void process(float inPlusL, float inMinusR, float& outPlusR, float& outMinusL) const noexcept {
        const float delta = k * (inPlusL - inMinusR);
        outPlusR = flushDenormal(inPlusL + delta);
        outMinusL = flushDenormal(inMinusR + delta);
    }
};

/**
 * Coupled bidirectional bowed-string waveguide (McIntyre-Woodhouse / Smith-Demoucron).
 * Splits the string at bow-bridge ratio beta (pos) into two fractional delay lines
 * and solves the hyperbolic friction junction in closed form every sample.
 * Naturally exhibits Helmholtz motion, S-motion, subharmonics, and raucous overpressure.
 */
struct BowedString {
    FracDelayLagrange3 bridgeDel;
    FracDelayLagrange3 nutDel;
    LossFilterC1C3 bridgeLoss;
    LossFilterC1C3 nutLoss;
    DispersionAllpass disp;
    OnePole velSmooth;
    OnePole pressSmooth;
    OnePole rosinLP;
    OnePole outDC;
    Rng rng;

    double sr = 44100.0;
    double delayBridge = 20.0;
    double delayNut = 180.0;
    double targetDelayBridge = 20.0;
    double targetDelayNut = 180.0;
    float targetDispCoeff = 0.0f;
    float targetBrG = 0.995f;
    float targetBrA = 0.2f;
    float targetNutG = 0.995f;
    float targetNutA = 0.2f;
    double paramAlpha = 0.0015;
    bool configured = false;
    float curVel = 0.0f;
    float curPress = 0.4f;

    void reset() noexcept {
        bridgeDel.reset();
        nutDel.reset();
        bridgeLoss.reset();
        nutLoss.reset();
        disp.reset();
        velSmooth.reset();
        pressSmooth.reset();
        rosinLP.reset();
        outDC.reset();
    }

    void init(double sampleRate, uint32_t seed = 0xB07E57u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        configured = false;
        paramAlpha = 1.0 - std::exp(-1.0 / std::max(1.0, sr * 0.015));
        rng.seed(seed);
        reset();
        velSmooth.setLowpass(25.0, sr);
        pressSmooth.setLowpass(25.0, sr);
        rosinLP.setLowpass(2800.0, sr);
        outDC.setLowpass(15.0, sr);
    }

    void configure(double freqHz, double pos, double decaySec, double hfDamp, double stiff,
                   bool snap = false) noexcept {
        if (sr <= 0.0) return;
        const double f = std::clamp(freqHz, 20.0, 0.35 * sr);
        const double beta = std::clamp(pos, 0.03, 0.5);
        DispersionAllpass tmpDisp;
        tmpDisp.setStiffness(stiff);
        targetDispCoeff = tmpDisp.coeff;

        const double period = sr / f;
        const double dispDel = tmpDisp.phaseDelayAt(f, sr);
        const double total = std::max(6.0, period - dispDel - 1.0);
        targetDelayBridge = std::max(1.5, total * beta);
        targetDelayNut = std::max(1.5, total * (1.0 - beta));

        LossFilterC1C3 tmpBrLoss;
        LossFilterC1C3 tmpNutLoss;
        tmpBrLoss.configure(targetDelayBridge * 2.0, decaySec, hfDamp, sr);
        tmpNutLoss.configure(targetDelayNut * 2.0, decaySec, hfDamp, sr);
        targetBrG = tmpBrLoss.g;
        targetBrA = tmpBrLoss.a;
        targetNutG = tmpNutLoss.g;
        targetNutA = tmpNutLoss.a;

        if (snap || !configured) {
            delayBridge = targetDelayBridge;
            delayNut = targetDelayNut;
            disp.coeff = targetDispCoeff;
            bridgeLoss.g = targetBrG;
            bridgeLoss.a = targetBrA;
            nutLoss.g = targetNutG;
            nutLoss.a = targetNutA;
            configured = true;
        }
    }

    void processSample(float targetVel, float targetPress, float rosinSlope, float blend,
                       float extExc, float& outBridge) noexcept {
        const float aF = static_cast<float>(paramAlpha);
        delayBridge += paramAlpha * (targetDelayBridge - delayBridge);
        delayNut += paramAlpha * (targetDelayNut - delayNut);
        disp.coeff += aF * (targetDispCoeff - disp.coeff);
        bridgeLoss.g += aF * (targetBrG - bridgeLoss.g);
        bridgeLoss.a += aF * (targetBrA - bridgeLoss.a);
        nutLoss.g += aF * (targetNutG - nutLoss.g);
        nutLoss.a += aF * (targetNutA - nutLoss.a);

        curVel = velSmooth.processLP(targetVel);
        curPress = pressSmooth.processLP(std::max(0.0f, targetPress));

        // Incoming velocity waves from bridge and nut (inverted at rigid terminations)
        const float vHiRaw = bridgeDel.read(delayBridge);
        const float vHi = -bridgeLoss.process(vHiRaw);
        const float vLo = -nutLoss.process(disp.process(nutDel.read(delayNut)));

        const float vIn = vHi + vLo + extExc;
        const float b = std::clamp(blend, 0.0f, 1.0f);

        // Rosin micro-asperity + creak perturbation on normal force
        const float noise = rosinLP.processLP(rng.bipolar());
        const float asperity = noise * (0.04f + 0.32f * b);
        const float fn = std::max(0.0f, curPress * (1.0f + asperity));

        // Closed-form hyperbolic stick-slip solution (Z0 normalized to 1.0 => 2*Z0 = 2.0)
        // Normal range: fn ~ 0.05..0.5 gives Helmholtz; > 0.65 enters S-motion / subharmonics / raucous
        const float muS = 0.85f + 0.25f * b;
        const float muD = 0.25f - 0.08f * b;
        const float alpha = std::max(0.5f, rosinSlope);

        float vRel = 0.0f;
        float fBow = 0.0f;
        const float vDiff = vIn - curVel;
        const float fStick = -2.0f * vDiff;

        if (fn <= 1e-6f || (std::fabs(curVel) <= 1e-5f && std::fabs(vIn) <= 1e-6f)) {
            fBow = 0.0f;
        } else if (std::fabs(fStick) <= fn * muS) {
            // Sticking: string moves with the bow
            fBow = fStick;
        } else {
            // Slipping: solve quadratic alpha*y^2 + qb*y - qc = 0 for y = |v_rel| > 0
            const float sign = (vDiff >= 0.0f) ? 1.0f : -1.0f;
            const float u = std::fabs(vDiff);
            const float qb = 1.0f - alpha * u + (alpha * fn * muD) * 0.5f;
            const float qc = std::max(0.0f, u - (fn * muS) * 0.5f);
            const float disc = std::max(0.0f, qb * qb + 4.0f * alpha * qc);
            const float y = (-qb + std::sqrt(disc)) / (2.0f * alpha);
            vRel = sign * y;
            fBow = 2.0f * (vRel - vDiff);
        }

        const float deltaV = fBow * 0.5f;
        const float vBridgeOut = flushDenormal(vLo + deltaV);
        const float vNutOut = flushDenormal(vHi + deltaV);

        bridgeDel.push(vBridgeOut);
        nutDel.push(vNutOut);

        outBridge = outDC.processHP(vHiRaw);
    }
};

/**
 * Open-loop breath / air-jet exciter with tuned embouchure edge-tone resonance.
 */
struct BlowExciter {
    OnePole pressSmooth;
    OnePole lp;
    OnePole hp;
    BiquadBPF edgeBPF;
    PinkNoise pink;
    Rng rng;
    double sr = 44100.0;
    double lastFreq = 220.0;
    double lastEmb = 1.0;

    void init(double sampleRate, uint32_t seed = 0xB107E5u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        pink.reset(seed);
        rng.seed(seed ^ 0x55AA55AAu);
        pressSmooth.reset();
        pressSmooth.setLowpass(25.0, sr);
        lp.reset();
        lp.setLowpass(3200.0, sr);
        hp.reset();
        hp.setLowpass(180.0, sr);
        edgeBPF.reset();
        edgeBPF.setBandpass(220.0, 10.0, sr);
    }

    float process(float pressure, float freqHz, float embRatio, float bright, float noiseAmt) noexcept {
        const float p = pressSmooth.processLP(std::clamp(pressure, 0.0f, 2.0f));
        if (p <= 1e-4f) return 0.0f;

        const double fJet = std::clamp(static_cast<double>(freqHz) * std::clamp(static_cast<double>(embRatio), 0.25, 4.0),
                                       40.0, 0.42 * sr);
        const double q = 8.0 + 16.0 * (1.0 - std::clamp(static_cast<double>(bright), 0.0, 1.0) * 0.5);
        edgeBPF.setBandpass(fJet, q, sr);

        const double fc = 600.0 + 5500.0 * std::clamp(static_cast<double>(bright), 0.0, 1.0);
        lp.setLowpass(fc, sr);

        const float rawNoise = pink.next() * 0.7f + rng.bipolar() * 0.3f;
        const float turb = lp.processLP(hp.processHP(rawNoise));
        const float edgeTone = edgeBPF.process(rawNoise) * 2.2f;
        const float env = p * std::sqrt(p);
        return flushDenormal((edgeTone + turb * (0.25f + 0.45f * noiseAmt)) * env * 0.28f);
    }
};

/**
 * Open-loop single/double reed excitation generator (self-oscillating reed pulse + breath noise).
 */
struct ReedExciter {
    OnePole pressSmooth;
    OnePole toneLP;
    PinkNoise pink;
    double sr = 44100.0;
    double phase = 0.0;

    void init(double sampleRate, uint32_t seed = 0x4EED51u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        pink.reset(seed);
        pressSmooth.reset();
        pressSmooth.setLowpass(25.0, sr);
        toneLP.reset();
        toneLP.setLowpass(2600.0, sr);
        phase = 0.0;
    }

    float process(float pressure, float freqHz, float bright, float stiff, float noiseAmt, bool doubleReed) noexcept {
        const float p = pressSmooth.processLP(std::clamp(pressure, 0.0f, 2.0f));
        if (p <= 0.05f) return 0.0f;

        const double f = std::clamp(static_cast<double>(freqHz), 30.0, 2000.0);
        phase += f / sr;
        if (phase >= 1.0) phase -= 1.0;

        const double duty = doubleReed ? (0.18 + 0.14 * (1.0 - stiff)) : (0.45 - 0.10 * stiff);
        const float reedPulse = (phase < duty) ? 1.0f : -0.35f;
        const float breath = pink.next() * 0.18f * noiseAmt;

        const double fc = 800.0 + 4800.0 * std::clamp(static_cast<double>(bright), 0.0, 1.0);
        toneLP.setLowpass(fc, sr);
        // Emphasize odd harmonics for single reed; narrow nasal pulse for double reed
        const float raw = std::tanh((reedPulse * 0.65f + breath) * (1.0f + 0.8f * stiff));
        const float shaped = toneLP.processLP(raw * (p - 0.05f));
        return flushDenormal(shaped * 0.35f);
    }
};

/**
 * Sample-accurate coupled wind exciter (air-jet / single-reed / double-reed / brass lip)
 * for gr.phys.bore~. Returns the total forward wave p+ entering the bore.
 */
struct CoupledWindExciter {
    OnePole pressSmooth;
    FracDelayLagrange3 jetDelay;
    OnePole jetLP;
    BiquadBPF lipRes;
    PinkNoise pink;
    double sr = 44100.0;
    double lastLipFreq = 146.83;

    void reset() noexcept {
        pressSmooth.reset();
        jetDelay.reset();
        jetLP.reset();
        lipRes.reset();
    }

    void init(double sampleRate, uint32_t seed = 0x71AD01u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        pink.reset(seed);
        reset();
        pressSmooth.setLowpass(25.0, sr);
        jetLP.setLowpass(2600.0, sr);
        lipRes.setBandpass(146.83, 5.0, sr);
    }

    // mode: 1 = blow (air jet), 2 = singlereed, 3 = doublereed, 4 = brass (lip)
    float process(int mode, float targetPress, float pMinus, double freqHz, float emb, float stiff,
                  float noiseAmt) noexcept {
        const float p = pressSmooth.processLP(std::clamp(targetPress, 0.0f, 2.0f));
        if (p <= 1e-4f) {
            jetDelay.push(0.0f);
            return 0.0f;
        }

        const float breathNoise = pink.next() * 0.025f * noiseAmt * p;

        if (mode == 1) {
            // Flute/organ jet: open-open pipe reflection + delayed jet nonlinearity
            const double jetSamples = std::clamp((sr / std::max(20.0, freqHz)) * 0.45 / std::max(0.25f, emb),
                                                 2.0, 2048.0);
            jetDelay.push(pMinus + breathNoise);
            const float delayed = jetLP.processLP(jetDelay.read(jetSamples));
            // The jet hits the labium off-centre: the bias makes the nonlinearity asymmetric, which
            // gives the even harmonics of an open pipe (a centred jet only makes odd ones)
            constexpr float kJetBias = 0.45f;
            const float jet = std::tanh((delayed * (1.8f + 1.5f * p) + breathNoise) * 2.2f + kJetBias)
                              - std::tanh(kJetBias);
            return flushDenormal(-0.90f * pMinus + jet * 0.22f * p + breathNoise);
        }

        if (mode == 4) {
            // Lip-driven brass: 2nd-order lip valve tuned to freq * emb modulates reflection
            // the bore pulls the lips about 5% flat: tune them slightly sharp so the note lands on freq
            constexpr double kLipTune = 1.055;
            const double fLip = std::clamp(freqHz * kLipTune * std::clamp(static_cast<double>(emb), 0.25, 4.0),
                                           30.0, 0.35 * sr);
            lipRes.setBandpass(fLip, 4.5 + 6.0 * stiff, sr);
            const float pMouth = p * 0.75f;
            const float dp = pMouth - pMinus + breathNoise * 0.35f;
            const float lipDisp = lipRes.process(dp);
            const float lipGain = std::clamp(0.45f - (1.2f + 0.8f * stiff) * lipDisp, -0.95f, 0.95f);
            const float pPlus = pMinus + dp * lipGain;
            return flushDenormal(std::tanh(pPlus * 1.1f) + breathNoise * 0.25f);
        }

        // Single/double reed (Smith/STK waveguide reed table):
        // pPlus = pMinus + dp * clamp(offset + slope * dp, -1, 1)
        const float pMouth = p * 0.78f;
        const float dp = pMouth - pMinus + breathNoise * 0.3f;
        const float offset = (mode == 3) ? (0.58f + 0.15f * stiff) : (0.68f + 0.12f * stiff);
        const float slope = (mode == 3) ? -(0.85f + 0.45f * stiff) : -(0.55f + 0.35f * stiff);
        const float reedGain = std::clamp(offset + slope * dp, -0.98f, 0.98f);
        float pPlus = pMinus + dp * reedGain;
        if (mode == 3) {
            pPlus = std::tanh(pPlus * 1.35f + 0.06f * pMouth);
        }
        return flushDenormal(pPlus);
    }
};

/**
 * Open-loop lip-buzz exciter for brass-like excitation of any resonator.
 */
struct LipExciter {
    OnePole pressSmooth;
    OnePole toneLP;
    PinkNoise pink;
    double sr = 44100.0;
    double phase = 0.0;

    void init(double sampleRate, uint32_t seed = 0xB4A551u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        pink.reset(seed);
        pressSmooth.reset();
        pressSmooth.setLowpass(25.0, sr);
        toneLP.reset();
        toneLP.setLowpass(2200.0, sr);
        phase = 0.0;
    }

    float process(float pressure, float freqHz, float embRatio, float bright, float noiseAmt) noexcept {
        const float p = pressSmooth.processLP(std::clamp(pressure, 0.0f, 2.0f));
        if (p <= 0.05f) return 0.0f;

        const double f = std::clamp(static_cast<double>(freqHz) * std::clamp(static_cast<double>(embRatio), 0.25, 4.0),
                                    30.0, 2000.0);
        phase += f / sr;
        if (phase >= 1.0) phase -= 1.0;

        // Asymmetric lip-opening pulse (stronger even+odd brass harmonics as pressure rises)
        const double x = std::max(0.0, std::sin(kTwoPi * phase) + 0.25 * (p - 0.5));
        const float pulse = static_cast<float>(x * x) - 0.22f;
        const float breath = pink.next() * 0.12f * noiseAmt;

        toneLP.setLowpass(700.0 + 3800.0 * std::clamp(static_cast<double>(bright), 0.0, 1.0), sr);
        return flushDenormal(toneLP.processLP((pulse * 0.45f + breath) * (p - 0.05f)) * 0.45f);
    }
};

/**
 * Stochastic particle / raindrop / granular impact exciter for rainsticks,
 * bouncing beads on membranes, and granular physical textures.
 */
struct RainExciter {
    static constexpr int kSubVoices = 6;
    std::array<MalletVoice, kSubVoices> grains{};
    Rng rng;
    double sr = 44100.0;
    int nextVoice = 0;
    double bounceTimer = 0.0;
    float bounceAmp = 0.0f;
    int bouncesLeft = 0;

    void init(double sampleRate, uint32_t seed = 0x4A1701u) noexcept {
        sr = (sampleRate > 0.0) ? sampleRate : 44100.0;
        rng.seed(seed);
        for (int i = 0; i < kSubVoices; ++i) {
            grains[i].init(sr, seed + static_cast<uint32_t>(i * 313));
            grains[i].active = false;
        }
        bounceTimer = 0.0;
        bouncesLeft = 0;
    }

    void spawnGrain(float amp, float hardness, float noiseAmt) noexcept {
        int idx = -1;
        for (int i = 0; i < kSubVoices; ++i) {
            if (!grains[i].active) { idx = i; break; }
        }
        if (idx < 0) {
            idx = nextVoice;
            nextVoice = (nextVoice + 1) % kSubVoices;
        }
        grains[idx].trigger(amp, hardness, noiseAmt, sr);
    }

    float process(float rateHz, float hardness, float bounce, float noiseAmt) noexcept {
        const float r = std::clamp(rateHz, 0.0f, 300.0f);
        if (r > 0.05f && sr > 0.0) {
            const float prob = r / static_cast<float>(sr);
            if (rng.uniform01() < prob) {
                const float amp = rng.range(0.18f, 0.85f);
                const float hard = std::clamp(hardness + rng.bipolar() * 0.25f, 0.0f, 2.0f);
                spawnGrain(amp, hard, noiseAmt);

                if (bounce > 0.05f && bouncesLeft == 0) {
                    bouncesLeft = 2 + static_cast<int>(bounce * 4.0f);
                    bounceAmp = amp * 0.62f;
                    bounceTimer = static_cast<double>(rng.range(0.025f, 0.075f)) * sr;
                }
            }
        }

        if (bouncesLeft > 0) {
            bounceTimer -= 1.0;
            if (bounceTimer <= 0.0) {
                spawnGrain(bounceAmp, std::clamp(hardness + 0.1f, 0.0f, 2.0f), noiseAmt);
                bounceAmp *= 0.58f;
                --bouncesLeft;
                bounceTimer = static_cast<double>(rng.range(0.015f, 0.045f)) * sr *
                              (0.5 + 0.5 * static_cast<double>(bouncesLeft) / 5.0);
            }
        }

        float sum = 0.0f;
        for (auto& g : grains) {
            if (g.active) sum += g.nextSample();
        }
        return flushDenormal(sum * 0.65f);
    }
};

}  // namespace gramsci::phys
