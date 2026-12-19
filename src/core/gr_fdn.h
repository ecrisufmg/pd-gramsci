/**
 * @file gr_fdn.h
 * @brief Feedback delay network reverberator with a reverberation time per band. No GUI, no Pd.
 *
 * Origin: adapted from the FdnReverb of the IEM Plug-in Suite (Sebastian Grill, Daniel Rudrich; Institute of
 * Electronic Music and Acoustics, Graz; GPL-3.0). See src/objects/NOTICE.md. The structure is the same:
 *  - N delay lines (a power of two, 4..256) whose lengths come from prime numbers, scaled by the "room size";
 *  - a Walsh-Hadamard transform as the (orthonormal, hence lossless) feedback matrix;
 *  - in each line, a high pass and the decay bands (low shelf, peak, high shelf; up to kMaxBands): each band gives
 *    its own decay, as a multiplier of the T60 of the mid band, and the gain of each line is raised to the power of its
 *    delay, so that the decay per second is the same in every line. A narrow peak with a long T60 rings (a resonance);
 *    the bands that lengthen the decay are scaled down together where they would add up to an endless tail;
 *  - a second network with a shorter T60 whose tail is subtracted, to build the reverberation up ("fade-in");
 *  - freeze: the network keeps what it holds (no input, no loss, no filters); it blends in and out over 50 ms.
 *  - room size: scales all the delay lengths; the lines glide to the new length (no clicks, a short pitch bend) and the
 *    feedback gains follow them. The dry/wet mix is equal power and smoothed.
 * Added here: delay modulation, a T60 given as multipliers of the mid band, the weighting of a diffuse Ambisonics
 * tail, any number of input and output channels, and the model of the T60 curve (t60At) used by the drawing.
 *
 * Channels: input channel c goes into line (c % size); output channel m takes line (m % size). With at least as many
 * lines as channels every channel has its own line, and the Hadamard matrix decorrelates them: this is how a multichannel
 * (Ambisonics) bus gets a diffuse tail, keeping the channel order.
 */
#ifndef GR_FDN_H
#define GR_FDN_H

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <vector>

#include "gr_amb.h"

#if defined(__SSE2__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

namespace gramsci {
namespace fdn {

constexpr int kMinSize = 4;
constexpr int kMaxSize = 256;
constexpr int kMaxChannels = 256;
constexpr int kMaxBands = 8;             // decay bands
constexpr float kMaxT60 = 90.0f;         // s: the longest decay the bands may add up to (stability margin)

enum BandType { LowShelf = 0, Peak = 1, HighShelf = 2 };

struct Band {
    int type = Peak;
    float freq = 1000.0f;        // Hz
    float mul = 1.0f;            // T60 here = t60 * mul (0.05..10; above 1 the band rings longer)
    float q = 0.707f;            // shelves: slope (up to 0.707: no overshoot); peaks: sharpness (up to 40)
    bool on = true;
};
constexpr float kMaxModMs = 10.0f;       // delay modulation: largest depth (the buffers keep this much spare)
constexpr float kMinRoomSize = 0.1f;     // room size: smallest scale of the delay lengths
constexpr float kMaxRoomSize = 2.0f;     // ... and the largest (networks of more than 64 lines stop at 1: memory)
constexpr float kRoomSpread = 20.0f;     // the fixed spread of the prime-number lengths (the old "room" setting)
constexpr float kGlideSlew = 0.3f;       // room size changes: a delay line moves at most this many samples per sample
constexpr float kGlideTau = 0.1f;        // ... and approaches its target with this time constant (s)
constexpr double kPi = 3.14159265358979323846;

struct Params {
    int lines = 64;              // delay lines (rounded to a power of two); 0 = chosen from the channel count
    float roomSize = 1.0f;       // 0.1..2: scale of all the delay lengths (1 = the reference room); changes glide
    float t60 = 5.0f;            // seconds: reverberation time of the mid band
    Band band[kMaxBands] = {{LowShelf, 100.0f, 1.0f, 0.5f, true}, {HighShelf, 2000.0f, 0.5f, 0.5f, true}};
    int nbands = 2;
    float boost = 1.0f;          // scale of the bands that lengthen the decay (set by boostLimit; 1 = as asked)
    int hpOrder = 0;             // high pass in each loop: 0 off, 1 = 6 dB/oct, 2 = 12, 3 = 24
    float hpFreq = 20.0f;
    float hpQ = 0.7f;
    float fadeIn = 0.1f;         // 0..1: the build-up network has t60 * fadeIn (below 0.01: none)
    float modDepth = 0.0f;       // ms: delay modulation, 0 = none
    float modRate = 0.5f;        // Hz
    float mix = 0.5f;            // 0 = only the input, 1 = only the tail; equal power (cos / sin) in between
    float gain = 1.0f;           // linear gain of the tail
    bool freeze = false;
    int amb = 0;                 // weights of a diffuse Ambisonics tail: 0 none, 1 SN3D, 2 N3D, 3 MaxN
    // per line: a linear gain of that line's output tap (empty = all 1). It balances which lines are heard
    // in the tail; it does not change the decay (the loop gain, and so T60, is set by t60).
    std::vector<float> nodeGain;
};

inline int pow2Size(int n) {
    int s = kMinSize;
    while (s < n && s < kMaxSize) s <<= 1;
    return s;
}

// the smallest network that gives every channel its own line (at least 32 lines)
inline int autoSize(int channels) { return pow2Size(std::max(32, channels)); }

// largest room size a network of that many lines can reach (the buffers are allocated for it)
inline float maxRoomSize(int lines) { return lines <= 64 ? kMaxRoomSize : 1.0f; }
inline float clampRoomSize(float s, int lines) { return std::clamp(s, kMinRoomSize, maxRoomSize(lines)); }

// ----------------------------------------------------------------------------------------------- delay lengths
inline const std::vector<int>& primes() {
    static const std::vector<int> v = [] {
        std::vector<int> out;
        out.reserve(5000);
        for (int n = 3; out.size() < 5000; n += 2) {
            bool prime = true;
            for (int d = 3; d * d <= n; d += 2) {
                if (n % d == 0) { prime = false; break; }
            }
            if (prime) out.push_back(n);
        }
        return out;
    }();
    return v;
}

// lengths in samples (the n-th prime / 10 ms): line i is a step longer than the previous one
inline std::vector<int> delayLengths(int size, double sr) {
    const std::vector<int>& pr = primes();
    const int r = static_cast<int>(std::lround(kRoomSpread));
    const int first = r / 10;
    std::vector<int> idx(static_cast<size_t>(size));
    idx[0] = std::max(first, 1);
    for (int i = 1; i < size; ++i) {
        float inc = static_cast<float>(first) + std::fabs(static_cast<float>(r - first)) / static_cast<float>(size) *
                                                    static_cast<float>(i);
        if (inc < 1.0f) inc = 1.0f;
        idx[static_cast<size_t>(i)] = idx[static_cast<size_t>(i - 1)] + static_cast<int>(std::lround(inc));
    }
    std::vector<int> d(static_cast<size_t>(size));
    for (int i = 0; i < size; ++i) {
        const int k = std::min(idx[static_cast<size_t>(i)], static_cast<int>(pr.size()) - 1);
        d[static_cast<size_t>(i)] = std::max(8, static_cast<int>(static_cast<double>(pr[static_cast<size_t>(k)]) * sr / 10000.0));
    }
    return d;
}

// the delay of a line of base length b at a room size, in samples
inline int scaledDelay(int base, float scale) {
    return std::max(8, static_cast<int>(std::lround(static_cast<double>(base) * static_cast<double>(scale))));
}

// --------------------------------------------------------------------------------------------------- filters
struct Coef { double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0; };

// (Robert Bristow-Johnson's cookbook, Q form)
inline Coef normalized(double b0, double b1, double b2, double a0, double a1, double a2) {
    Coef c;
    c.b0 = b0 / a0; c.b1 = b1 / a0; c.b2 = b2 / a0; c.a1 = a1 / a0; c.a2 = a2 / a0;
    return c;
}

inline Coef lowShelf(double sr, double f, double q, double gain) {
    const double A = std::sqrt(std::max(0.0, gain));
    const double w = 2.0 * kPi * std::clamp(f, 2.0, 0.49 * sr) / sr;
    const double co = std::cos(w), beta = std::sin(w) * std::sqrt(A) / q;
    const double am = A - 1.0, ap = A + 1.0;
    return normalized(A * (ap - am * co + beta), A * 2.0 * (am - ap * co), A * (ap - am * co - beta),
                ap + am * co + beta, -2.0 * (am + ap * co), ap + am * co - beta);
}

inline Coef highShelf(double sr, double f, double q, double gain) {
    const double A = std::sqrt(std::max(0.0, gain));
    const double w = 2.0 * kPi * std::clamp(f, 2.0, 0.49 * sr) / sr;
    const double co = std::cos(w), beta = std::sin(w) * std::sqrt(A) / q;
    const double am = A - 1.0, ap = A + 1.0;
    return normalized(A * (ap + am * co + beta), A * -2.0 * (am + ap * co), A * (ap + am * co - beta),
                ap - am * co + beta, 2.0 * (am - ap * co), ap - am * co - beta);
}

inline Coef peaking(double sr, double f, double q, double gain) {
    const double A = std::sqrt(std::max(0.0, gain));
    const double w = 2.0 * kPi * std::clamp(f, 2.0, 0.49 * sr) / sr;
    const double co = std::cos(w), al = std::sin(w) / (2.0 * q);
    return normalized(1.0 + al * A, -2.0 * co, 1.0 - al * A, 1.0 + al / A, -2.0 * co, 1.0 - al / A);
}

inline Coef highPass2(double sr, double f, double q) {
    const double w = 2.0 * kPi * std::clamp(f, 2.0, 0.49 * sr) / sr;
    const double co = std::cos(w), al = std::sin(w) / (2.0 * q);
    return normalized((1.0 + co) * 0.5, -(1.0 + co), (1.0 + co) * 0.5, 1.0 + al, -2.0 * co, 1.0 - al);
}

// |H| at frequency f
inline double magnitude(const Coef& c, double sr, double f) {
    const double w = 2.0 * kPi * f / sr;
    const std::complex<double> z1 = std::polar(1.0, -w), z2 = std::polar(1.0, -2.0 * w);
    const std::complex<double> num = c.b0 + c.b1 * z1 + c.b2 * z2, den = 1.0 + c.a1 * z1 + c.a2 * z2;
    return std::abs(num) / std::max(1e-30, std::abs(den));
}

struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1 = 0, z2 = 0;
    void set(const Coef& c) {
        b0 = static_cast<float>(c.b0); b1 = static_cast<float>(c.b1); b2 = static_cast<float>(c.b2);
        a1 = static_cast<float>(c.a1); a2 = static_cast<float>(c.a2);
    }
    inline float run(float x) {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
    void reset() { z1 = z2 = 0.0f; }
};

// shelf gain given in dB per second of a line of delay tau, as a linear gain
inline double lineGain(double dbPerSecond, double tau) {
    return std::pow(10.0, std::max(-120.0, dbPerSecond * tau) / 20.0);
}

// The shelf gains (dB per second) that give T60 multipliers lowMul and highMul: the band decays 60 / (t60 * mul) dB/s
// against 60 / t60 in the mid band
inline double shelfDbPerSecond(float t60, float mul) {
    return -60.0 / static_cast<double>(t60) * (1.0 / static_cast<double>(std::max(mul, 0.02f)) - 1.0);
}

inline Coef hpCoef(const Params& p, double sr, int stage) {
    if (p.hpOrder == 1) {
        // first order: bilinear transform of s / (s + w)
        const double t = std::tan(kPi * std::clamp(static_cast<double>(p.hpFreq), 2.0, 0.49 * sr) / sr);
        Coef c;
        c.b0 = 1.0 / (1.0 + t); c.b1 = -c.b0; c.b2 = 0.0;
        c.a1 = (t - 1.0) / (1.0 + t); c.a2 = 0.0;
        return c;
    }
    const double q = p.hpOrder == 3 ? (stage == 0 ? 0.5412 : 1.3066) : static_cast<double>(p.hpQ);   // 4th-order Butterworth
    return highPass2(sr, p.hpFreq, q);
}

inline float maxQ(int type) { return type == Peak ? 40.0f : 0.707f; }

// the filter of one band in a line of delay tau (s); t60: of the mid band; boost: see Params::boost
inline Coef bandCoef(const Band& b, double sr, float t60, double tau, float boost) {
    double db = shelfDbPerSecond(t60, b.mul);
    if (db > 0.0) db *= static_cast<double>(boost);
    const double g = lineGain(db, tau);
    const double q = std::clamp(static_cast<double>(b.q), 0.1, static_cast<double>(maxQ(b.type)));
    if (b.type == LowShelf) return lowShelf(sr, b.freq, q, g);
    if (b.type == HighShelf) return highShelf(sr, b.freq, q, g);
    return peaking(sr, b.freq, q, g);
}

// mean delay (s) of the lines of a network
inline double meanTau(const Params& p, double sr, int size) {
    const std::vector<int> d = delayLengths(size, sr);
    const float scale = clampRoomSize(p.roomSize, size);
    double s = 0.0;
    for (int v : d) s += static_cast<double>(scaledDelay(v, scale));
    return s / std::max<size_t>(1, d.size()) / sr;
}

// Bands that lengthen the decay add up where they overlap; past 0 dB per second the tail would never end. Returns the
// factor (0..1] for the dB of those bands that keeps the longest T60 under kMaxT60 (checked on a log grid).
inline float boostLimit(const Params& p, double sr, double tau) {
    bool any = false;
    for (int i = 0; i < p.nbands; ++i) any = any || (p.band[i].on && p.band[i].mul > 1.0f);
    if (!any || tau <= 0.0) return 1.0f;
    const double floorRate = -60.0 / static_cast<double>(kMaxT60);       // dB/s: the slowest decay allowed
    auto worst = [&](float k) {
        double w = -1e9;
        for (int j = 0; j < 96; ++j) {
            const double f = 20.0 * std::pow(1000.0, j / 95.0);
            if (f >= 0.49 * sr) break;
            double rate = -60.0 / std::max(0.01, static_cast<double>(p.t60));
            for (int i = 0; i < p.nbands; ++i)
                if (p.band[i].on) rate += 20.0 * std::log10(std::max(1e-12, magnitude(bandCoef(p.band[i], sr, p.t60, tau, k), sr, f))) / tau;
            w = std::max(w, rate);
        }
        return w;
    };
    if (worst(1.0f) <= floorRate) return 1.0f;
    float lo = 0.0f, hi = 1.0f;
    for (int it = 0; it < 14; ++it) {
        const float m = 0.5f * (lo + hi);
        (worst(m) <= floorRate ? lo : hi) = m;
    }
    return lo;
}

// The T60 the network gives at frequency f (Hz), from the same filters it runs: the mean decay of its lines.
// No allocation beyond the line list (call it from the control side). p.boost must be set (boostLimit).
inline double t60At(const Params& p, double sr, double f, int size) {
    const std::vector<int> d = delayLengths(size, sr);
    const float scale = clampRoomSize(p.roomSize, size);
    const double gMid = std::pow(10.0, -3.0 / std::max(0.01, static_cast<double>(p.t60)));    // per second
    const int step = std::max(1, size / 12);
    double rate = 0.0;       // dB per second, positive = decay
    int n = 0;
    for (int i = 0; i < size; i += step) {
        const double tau = static_cast<double>(scaledDelay(d[static_cast<size_t>(i)], scale)) / sr;
        double gain = std::pow(gMid, tau);
        for (int b = 0; b < p.nbands; ++b)
            if (p.band[b].on) gain *= magnitude(bandCoef(p.band[b], sr, p.t60, tau, p.boost), sr, f);
        if (p.hpOrder > 0) {
            gain *= magnitude(hpCoef(p, sr, 0), sr, f);
            if (p.hpOrder == 3) gain *= magnitude(hpCoef(p, sr, 1), sr, f);
        }
        rate += -20.0 * std::log10(std::max(1e-12, gain)) / tau;
        ++n;
    }
    rate /= std::max(1, n);
    return rate > 1e-9 ? 60.0 / rate : 1e6;
}

// ----------------------------------------------------------------------------------------------- one network
class Net {
public:
    struct Line {
        int offset = 0;          // start of its buffer in buf_
        int len = 0;             // buffer length
        int base = 0;            // delay in samples at room size 1
        int target = 0;          // delay (integer, samples) the line is moving to
        float d = 0.0f;          // delay now (fractional while the room size glides)
        float dEnd = 0.0f;       // delay at the end of the block
        float dInc = 0.0f;       // change per sample in this block
        int wr = 0;
        float fb = 0.0f;         // feedback gain (the matrix scale included)
        float outg = 1.0f;       // per node gain of the output tap (see Params::nodeGain)
        float lx = 0.0f, ly = 1.0f, eps = 0.0f;   // modulation oscillator
        Biquad hp[2], eq[kMaxBands];
    };

    int size() const { return n_; }

    // Structure: only when the number of lines or the sample rate change (allocates, clears).
    // maxScale: the largest room size the buffers must hold
    void build(int size, double sr, float maxScale, float scale) {
        n_ = size;
        sr_ = sr;
        maxScale_ = maxScale;
        const std::vector<int> d = delayLengths(size, sr);
        const int spare = static_cast<int>(kMaxModMs * 0.001 * sr) + 4;
        lines_.assign(static_cast<size_t>(size), Line{});
        int off = 0;
        for (int i = 0; i < size; ++i) {
            Line& l = lines_[static_cast<size_t>(i)];
            l.base = d[static_cast<size_t>(i)];
            l.target = scaledDelay(l.base, scale);
            l.d = l.dEnd = static_cast<float>(l.target);
            l.len = scaledDelay(l.base, maxScale) + spare + 2;
            l.offset = off;
            off += l.len;
            // each line has its own phase and slightly its own rate
            const double ph = 2.0 * kPi * std::fmod(0.6180339887 * i, 1.0);
            l.lx = static_cast<float>(std::sin(ph));
            l.ly = static_cast<float>(std::cos(ph));
        }
        buf_.assign(static_cast<size_t>(off), 0.0f);
        t_.assign(static_cast<size_t>(size), 0.0f);
        scale_ = 1.0f / std::sqrt(static_cast<float>(size));
        moving_ = false;
    }

    void clear() {
        std::fill(buf_.begin(), buf_.end(), 0.0f);
        for (Line& l : lines_) { l.hp[0].reset(); l.hp[1].reset(); for (Biquad& q : l.eq) q.reset(); }
    }

    // mean delay of the lines (at the end of the block), in seconds
    double meanDelay() const {
        double s = 0.0;
        for (const Line& l : lines_) s += static_cast<double>(l.dEnd);
        return lines_.empty() ? 0.0 : s / static_cast<double>(lines_.size()) / sr_;
    }

    bool matches(int size, double sr) const { return n_ == size && sr_ == sr; }

    // New room size: the lines glide to it (immediate: jump, for a network that has just been built)
    void setRoomSize(float scale, bool immediate) {
        for (Line& l : lines_) {
            l.target = scaledDelay(l.base, std::min(scale, maxScale_));
            if (immediate) l.d = l.dEnd = static_cast<float>(l.target);
        }
    }

    // takes the delays of another network of the same size (a network built while the other one is gliding)
    void copyDelays(const Net& o) {
        if (o.lines_.size() != lines_.size()) return;
        for (size_t i = 0; i < lines_.size(); ++i) {
            lines_[i].target = o.lines_[i].target;
            lines_[i].d = o.lines_[i].d;
            lines_[i].dEnd = o.lines_[i].dEnd;
        }
    }

    // Before a block of n samples: where each delay will be at its end. Returns true while a line is still moving.
    bool beginBlock(int n) {
        moving_ = false;
        const float alpha = std::exp(-static_cast<float>(n) / (kGlideTau * static_cast<float>(sr_)));
        const float cap = kGlideSlew * static_cast<float>(n);
        const float floorStep = 0.01f * static_cast<float>(n);
        for (Line& l : lines_) {
            const float delta = static_cast<float>(l.target) - l.d;
            if (delta == 0.0f) { l.dInc = 0.0f; l.dEnd = l.d; continue; }
            float step = std::min(std::max(std::fabs(delta) * (1.0f - alpha), floorStep), cap);
            if (step >= std::fabs(delta)) {
                l.dEnd = static_cast<float>(l.target);
            } else {
                l.dEnd = l.d + (delta > 0.0f ? step : -step);
                moving_ = true;
            }
            l.dInc = (l.dEnd - l.d) / static_cast<float>(std::max(1, n));
        }
        return moving_;
    }

    void endBlock() {
        for (Line& l : lines_) { l.d = l.dEnd; l.dInc = 0.0f; }
    }

    bool moving() const { return moving_; }

    // Coefficients: t60Scale multiplies the reverberation time (the fade-in network uses fadeIn)
    void tune(const Params& p, float t60Scale) {
        const float t60 = std::max(0.01f, p.t60 * t60Scale);
        const double gMid = std::pow(10.0, -3.0 / static_cast<double>(t60));
        hpOrder_ = p.hpOrder;
        nb_ = 0;
        for (int b = 0; b < p.nbands; ++b)
            if (p.band[b].on) active_[nb_++] = b;
        for (Line& l : lines_) {
            const double tau = static_cast<double>(l.dEnd) / sr_;
            l.fb = static_cast<float>(std::pow(gMid, tau)) * scale_;
            for (int k = 0; k < nb_; ++k) l.eq[k].set(bandCoef(p.band[active_[k]], sr_, t60, tau, p.boost));
            if (p.hpOrder > 0) l.hp[0].set(hpCoef(p, sr_, 0));
            if (p.hpOrder == 3) l.hp[1].set(hpCoef(p, sr_, 1));
        }
        // per node gain of the output tap: it does not touch the loop (stability is the same as without it)
        const bool haveTrim = !p.nodeGain.empty();
        for (size_t i = 0; i < lines_.size(); ++i) {
            float k = haveTrim && i < p.nodeGain.size() ? p.nodeGain[i] : 1.0f;
            if (!(k >= 0.0f)) k = 1.0f;                              // also NaN
            lines_[i].outg = k;
        }
    }

    void modulate(float depthMs, float rateHz) {
        depth_ = std::clamp(depthMs, 0.0f, kMaxModMs) * 0.001f * static_cast<float>(sr_);
        for (size_t i = 0; i < lines_.size(); ++i) {
            const double r = static_cast<double>(rateHz) * (0.8 + 0.4 * std::fmod(0.7548776662 * static_cast<double>(i), 1.0));
            lines_[i].eps = static_cast<float>(2.0 * std::sin(kPi * r / sr_));
        }
    }

    // One sample: inj = what goes into each line (size values), tail = what comes out of each line.
    // frz: 0 = running, 1 = frozen (the network keeps what it holds, no input, no loss); in between it is a blend.
    inline void step(const float* inj, float* tail, float frz) {
        float* t = t_.data();
        const int n = n_;
        const float* b = buf_.data();
        const bool glide = moving_;
        for (int i = 0; i < n; ++i) {
            Line& l = lines_[static_cast<size_t>(i)];
            float y;
            if (depth_ > 0.0f || glide) {
                float dd = l.d;
                if (glide) { l.d += l.dInc; dd = l.d; }
                if (depth_ > 0.0f) {
                    l.lx += l.eps * l.ly;
                    l.ly -= l.eps * l.lx;
                    dd += std::min(depth_, dd - 4.0f) * l.lx;
                }
                const int di = static_cast<int>(dd);
                const float fr = dd - static_cast<float>(di);
                int i0 = l.wr - di;
                if (i0 < 0) i0 += l.len;
                int i1 = i0 - 1;
                if (i1 < 0) i1 += l.len;
                y = b[l.offset + i0] * (1.0f - fr) + b[l.offset + i1] * fr;
            } else {
                int i0 = l.wr - l.target;
                if (i0 < 0) i0 += l.len;
                y = b[l.offset + i0];
            }
            tail[i] = y * l.outg;
            if (frz >= 1.0f) {
                t[i] = y * scale_;
                continue;
            }
            float v = y + inj[i];
            if (hpOrder_ > 0) {
                v = l.hp[0].run(v);
                if (hpOrder_ == 3) v = l.hp[1].run(v);
            }
            for (int k = 0; k < nb_; ++k) v = l.eq[k].run(v);
            const float val = v * l.fb;
            t[i] = frz > 0.0f ? val * (1.0f - frz) + y * scale_ * frz : val;
        }
        hadamard(t, n);
        float* w = buf_.data();
        for (int i = 0; i < n; ++i) {
            Line& l = lines_[static_cast<size_t>(i)];
            w[l.offset + l.wr] = t[i];
            if (++l.wr >= l.len) l.wr = 0;
        }
    }

private:
    static inline void hadamard(float* t, int n) {
        for (int len = 1; len < n; len <<= 1)
            for (int i = 0; i < n; i += len << 1)
                for (int j = i; j < i + len; ++j) {
                    const float u = t[j], v = t[j + len];
                    t[j] = u + v;
                    t[j + len] = u - v;
                }
    }

    int n_ = 0;
    double sr_ = 48000.0;
    int nb_ = 0;                 // bands that are on, and which
    int active_[kMaxBands] = {};
    float maxScale_ = 1.0f;
    float scale_ = 1.0f;
    float depth_ = 0.0f;
    bool moving_ = false;
    int hpOrder_ = 0;
    std::vector<Line> lines_;
    std::vector<float> buf_, t_;
};

// Flush denormals to zero while a block is processed (the tail of a reverb decays into them)
class NoDenormals {
public:
    NoDenormals() {
#if defined(__SSE2__) || defined(_M_X64)
        saved_ = _mm_getcsr();
        _mm_setcsr(saved_ | 0x8040u);
#elif defined(__aarch64__)
        uint64_t fpcr;
        __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
        saved_ = fpcr;
        __asm__ __volatile__("msr fpcr, %0" ::"r"(fpcr | (1ull << 24)));
#endif
    }
    ~NoDenormals() {
#if defined(__SSE2__) || defined(_M_X64)
        _mm_setcsr(static_cast<unsigned>(saved_));
#elif defined(__aarch64__)
        __asm__ __volatile__("msr fpcr, %0" ::"r"(saved_));
#endif
    }
    NoDenormals(const NoDenormals&) = delete;
    NoDenormals& operator=(const NoDenormals&) = delete;

private:
    uint64_t saved_ = 0;
};

// ----------------------------------------------------------------------------------------------- the reverb
class Reverb {
public:
    // Reference reverberation energy time: with t60 = 5 s the tail has as much power as the input (split over the taps)
    static constexpr double kRefTau = 5.0 / 13.8155;
    static constexpr float kMixTau = 0.02f;       // s: smoothing of the dry/wet mix
    static constexpr float kFreezeTime = 0.05f;   // s: the freeze blends in and out over this time

    // Takes new parameters; allocates only when the structure changes. channels: inputs and outputs of the next block
    void apply(const Params& p, int nin, int nout, double sr) {
        const int want = p.lines > 0 ? pow2Size(p.lines) : autoSize(std::max(nin, nout));
        const bool fade = p.fadeIn >= 0.01f;
        const float room = clampRoomSize(p.roomSize, want);
        bool fresh = false;
        if (!main_.matches(want, sr)) {
            main_.build(want, sr, maxRoomSize(want), room);
            fresh = true;
        } else {
            main_.setRoomSize(room, false);
        }
        if (fade ? !fade_.matches(want, sr) : fade_.size() == 0) {
            fade_.build(fade ? want : kMinSize, sr, maxRoomSize(want), room);
            if (fade && !fresh) fade_.copyDelays(main_);
            fresh = fresh || fade;
        } else if (fade) {
            fade_.setRoomSize(room, false);
        }
        p_ = p;
        p_.boost = boostLimit(p_, sr, main_.meanDelay());
        sr_ = sr;
        nin_ = std::clamp(nin, 0, kMaxChannels);
        nout_ = std::clamp(nout, 0, kMaxChannels);
        main_.tune(p_, 1.0f);
        main_.modulate(p.modDepth, p.modRate);
        if (fade) {
            fade_.tune(p_, std::clamp(p.fadeIn, 0.01f, 1.0f));
            fade_.modulate(p.modDepth, p.modRate);
        }
        useFade_ = fade;
        const int n = main_.size();
        inj_.assign(static_cast<size_t>(n), 0.0f);
        tailMain_.assign(static_cast<size_t>(n), 0.0f);
        tailFade_.assign(static_cast<size_t>(n), 0.0f);
        outW_.assign(static_cast<size_t>(nout_), 1.0f);
        updateLevel();
        if (fresh) {
            mixNow_ = std::clamp(p.mix, 0.0f, 1.0f);
            setMixGains();
            frzNow_ = p.freeze ? 1.0f : 0.0f;
            main_.clear();
            fade_.clear();
        }
    }

    void clear() { main_.clear(); fade_.clear(); }
    int size() const { return main_.size(); }
    int outputs() const { return nout_; }

    // in: nin channels of n samples; out: nout channels of n samples. In and out may share memory only per channel.
    void process(const float* const* in, float* const* out, int n) {
        const int S = main_.size();
        if (S <= 0) return;
        NoDenormals guard;
        // room size glide: the feedback gains follow the delays, block by block
        const bool glide = main_.beginBlock(n);
        if (useFade_) fade_.beginBlock(n);
        if (glide) {
            main_.tune(p_, 1.0f);
            if (useFade_) fade_.tune(p_, std::clamp(p_.fadeIn, 0.01f, 1.0f));
            updateLevel();
        }
        const float mixEnd = std::clamp(p_.mix, 0.0f, 1.0f);
        const float mixCoef = 1.0f - std::exp(-1.0f / (kMixTau * static_cast<float>(sr_)));
        const float frzEnd = p_.freeze ? 1.0f : 0.0f;
        const float frzStep = 1.0f / (kFreezeTime * static_cast<float>(sr_));
        const float gain = p_.gain;
        float* inj = inj_.data();
        float* tm = tailMain_.data();
        float* tf = tailFade_.data();
        for (int s = 0; s < n; ++s) {
            if (frzNow_ != frzEnd) {
                frzNow_ = frzEnd > frzNow_ ? std::min(frzNow_ + frzStep, frzEnd) : std::max(frzNow_ - frzStep, frzEnd);
            }
            const float run = 1.0f - frzNow_;
            if (run > 0.0f) {
                for (int i = 0; i < S; ++i) {
                    float a = 0.0f;
                    for (int c = i; c < nin_; c += S) a += in[c][s];
                    inj[i] = a * run;
                }
                injZero_ = false;
            } else if (!injZero_) {
                std::fill(inj_.begin(), inj_.end(), 0.0f);
                injZero_ = true;
            }
            main_.step(inj, tm, frzNow_);
            if (useFade_) fade_.step(inj, tf, 0.0f);
            if (mixNow_ != mixEnd) {
                mixNow_ += (mixEnd - mixNow_) * mixCoef;
                if (std::fabs(mixEnd - mixNow_) < 1e-5f) mixNow_ = mixEnd;
                setMixGains();
            }
            const float wg = wetG_ * gain;
            for (int m = 0; m < nout_; ++m) {
                const int i = m % S;
                const float tail = useFade_ ? tm[i] - tf[i] : tm[i];
                const float dry = m < nin_ ? in[m][s] : 0.0f;
                out[m][s] = dry * dryG_ + wg * outW_[static_cast<size_t>(m)] * tail;
            }
        }
        main_.endBlock();
        if (useFade_) fade_.endBlock();
    }

private:
    // equal-power mix
    void setMixGains() {
        const float a = mixNow_ * static_cast<float>(kPi) * 0.5f;
        dryG_ = mixNow_ >= 1.0f ? 0.0f : std::cos(a);
        wetG_ = mixNow_ <= 0.0f ? 0.0f : std::sin(a);
    }

    // per output channel: weight of the tail (diffuse Ambisonics field) and the level that makes the tail as strong
    // whatever the number of lines that are tapped and the room size: each line holds about
    // t60 / (13.8 * lines * mean delay) of the input power
    void updateLevel() {
        const int n = main_.size();
        const int taps = std::min(nout_, n);
        const float level = static_cast<float>(std::sqrt(static_cast<double>(n) * main_.meanDelay() / (static_cast<double>(std::max(1, taps)) * kRefTau)));
        for (int m = 0; m < nout_; ++m) outW_[static_cast<size_t>(m)] = level * diffuseWeight(m);
    }

    // diffuse-field level of Ambisonics channel m: equal power in N3D, so 1 / sqrt(2l + 1) in SN3D
    float diffuseWeight(int m) const {
        if (p_.amb == 0 || m >= amb::kMaxChannels) return 1.0f;
        const int order = static_cast<int>(std::lround(std::sqrt(static_cast<double>(nout_)))) - 1;
        if (order < 0 || order > amb::kMaxOrder || (order + 1) * (order + 1) != nout_) return 1.0f;
        const amb::Norm norm = p_.amb == 1 ? amb::Norm::SN3D : p_.amb == 2 ? amb::Norm::N3D : amb::Norm::MaxN;
        return amb::normFactorFromSN3D(norm, m) / amb::tables().sn3d_to_n3d[m];
    }

    Params p_;
    double sr_ = 48000.0;
    int nin_ = 0, nout_ = 0;
    bool useFade_ = false;
    bool injZero_ = false;
    float mixNow_ = 0.5f, dryG_ = 0.7071f, wetG_ = 0.7071f;
    float frzNow_ = 0.0f;
    Net main_, fade_;
    std::vector<float> inj_, tailMain_, tailFade_, outW_;
};

}  // namespace fdn
}  // namespace gramsci

#endif
