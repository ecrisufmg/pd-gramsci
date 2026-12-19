/**
 * @file gr_spectral.h
 * @brief Spectral spatializer: STFT of an Ambisonics bus, per-bin direction from the intensity vector,
 *        dispersion (offset, spread, random walk, band morph) and re-encoding back to the bus.
 *
 * No GUI. The analysis takes the first four channels (W, Y, Z, X in ACN); a mono input has no direction, so the
 * object receives the generated one (Params::dir_amb = false). Every bin is re-encoded with the coefficients of the
 * chosen direction, which is linear in the bus: nothing filters the channels with different responses.
 *
 * Per bin: the spectrum of W is kept (magnitude and phase); the direction is smoothed and can wander
 * (range/rate: a new random target "rate" times a second, interpolated), be spread around the axis, and the band (low..high) decides which bins survive. The morph
 * 0..1 goes from the A values to the B values with a curve (linear, hann, exponential).
 *
 * Cost: the inverse FFT is per output channel, so order 1 (4 channels) is the default; order 3 is 4x the cost.
 */
#ifndef GR_SPECTRAL_H
#define GR_SPECTRAL_H

#include "m_pd.h"
#include "gr_amb.h"
#include "gr_conv.h"
#include "gr_grain.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <vector>

namespace gramsci {
namespace spectral {

struct Params {
    int fft = 1024;
    int hop_div = 2;                 // 2 or 4
    int order = 1;                   // output order; 1..3
    amb::Norm norm = amb::Norm::SN3D;
    float threshold_db = -72.0f;
    bool dir_amb = true;             // false: generate the direction from azi/el (works with a mono input)
    float aziA = 0.0f, elA = 0.0f;   // offset on the estimated direction (amb) or the direction itself (gen)
    float aziB = 0.0f, elB = 0.0f;
    float spreadA = 0.0f, spreadB = 0.0f;    // degrees
    float rangeA = 0.0f, rangeB = 0.0f;      // degrees (random walk amplitude)
    float rateA = 0.2f, rateB = 0.2f;        // Hz (random walk speed)
    float loA = 20.0f, hiA = 20000.0f;       // survival band A (Hz)
    float loB = 20.0f, hiB = 20000.0f;       // survival band B
    float morph = 0.0f;                      // 0..1, A -> B
    float gain_db = 0.0f;
    int curve = 0;                           // morph curve: 0 lin, 1 hann, 2 exp
    int seed = 12345;
};

inline float morphCurve(int curve, float m) {
    m = std::clamp(m, 0.0f, 1.0f);
    switch (curve) {
        case 1: return 0.5f - 0.5f * std::cos(3.14159265358979323846f * m);   // hann
        case 2: return std::exp2(6.0f * (m - 1.0f));                          // exponential (slow start)
        default: return m;
    }
}

class Engine {
public:
    void init(double sr, int nin, int nout, int fft = 1024, int hopdiv = 4) {
        sr_ = sr;
        nin_ = std::max(1, std::min(nin, 4));
        nout_ = std::max(1, std::min(nout, amb::kMaxChannels));
        setupFrame(fft, hopdiv);
        seed_ = 12345;
        reset();
    }

    void reset() {
        for (auto& v : inbuf_) std::fill(v.begin(), v.end(), 0.0f);
        for (auto& v : outbuf_) std::fill(v.begin(), v.end(), 0.0f);
        for (auto& v : az_) v = 0.0f;
        for (auto& v : el_) v = 0.0f;
        rng_.seed(static_cast<unsigned>(seed_));
        for (auto& v : unitAz_) v = rng_.bi();
        for (auto& v : unitEl_) v = rng_.bi();
        for (auto* w : {&fromAz_, &fromEl_, &toAz_, &toEl_})
            for (auto& v : *w) v = rng_.bi();
        for (auto& v : walk_) v = 0.5f * (rng_.bi() + 1.0f);     // the bins do not change target together
        count_ = 0;
        wpos_ = 0;
        qpos_ = 1 << 30;
        warm_ = 0;
    }

    void process(const float* const* in, int nin, float* const* out, int nout, int n, const Params& p) {
        if (!ready_) return;
        if (p.seed != seed_) {
            seed_ = p.seed;
            rng_.seed(static_cast<unsigned>(seed_));
            for (auto& v : unitAz_) v = rng_.bi();
            for (auto& v : unitEl_) v = rng_.bi();
        }
        const int use_in = std::min(std::min(nin, nin_), 4);
        const int use_out = std::max(1, std::min(nout, nout_));
        for (int i = 0; i < n; ++i) {
            for (int c = 0; c < use_in; ++c) inbuf_[static_cast<size_t>(c)][static_cast<size_t>(wpos_)] = in[c][i];
            for (int c = 0; c < use_out; ++c) out[c][i] = qpos_ < hop_ ? outq_[static_cast<size_t>(c)][static_cast<size_t>(qpos_)] : 0.0f;
            if (qpos_ < hop_) ++qpos_;
            wpos_ = (wpos_ + 1) % n_;
            if (++count_ >= hop_) {
                count_ = 0;
                if (++warm_ * hop_ >= n_) {
                    frame(p);
                    for (int c = 0; c < use_out; ++c) {
                        for (int k = 0; k < hop_; ++k) outq_[static_cast<size_t>(c)][static_cast<size_t>(k)] = outbuf_[static_cast<size_t>(c)][static_cast<size_t>(k)];
                        std::memmove(outbuf_[static_cast<size_t>(c)].data(), outbuf_[static_cast<size_t>(c)].data() + hop_,
                                     sizeof(float) * static_cast<size_t>(n_ - hop_));
                        std::fill(outbuf_[static_cast<size_t>(c)].end() - hop_, outbuf_[static_cast<size_t>(c)].end(), 0.0f);
                    }
                    qpos_ = 0;
                }
            }
        }
    }

    int latency() const { return n_; }

private:
    void setupFrame(int fft, int hopdiv) {
        fft = fft ? fft : 1024;
        n_ = fft;
        hop_ = std::max(1, n_ / std::max(1, std::min(hopdiv, 8)));
        bins_ = n_ / 2 + 1;
        fft_.setup(n_);
        win_.resize(static_cast<size_t>(n_));
        for (int i = 0; i < n_; ++i) {
            const double a = 2.0 * 3.14159265358979323846 * i / n_;
            win_[static_cast<size_t>(i)] = static_cast<float>(std::sqrt(std::max(0.0, 0.5 - 0.5 * std::cos(a))));
        }
        winNorm_ = 0.0f;
        for (int s = 0; s < n_; s += hop_) winNorm_ += win_[static_cast<size_t>(s)] * win_[static_cast<size_t>(s)];
        winNorm_ = winNorm_ > 1e-6f ? 1.0f / winNorm_ : 1.0f;
        fullScale_ = 0.0f;                       // magnitude of the peak bin of a sine of amplitude 1
        for (float w : win_) fullScale_ += 0.5f * w;
        inbuf_.assign(4, std::vector<float>(static_cast<size_t>(n_), 0.0f));
        outbuf_.assign(static_cast<size_t>(nout_), std::vector<float>(static_cast<size_t>(n_), 0.0f));
        outq_.assign(static_cast<size_t>(nout_), std::vector<float>(static_cast<size_t>(hop_), 0.0f));
        spec_.assign(static_cast<size_t>(n_), {0.0f, 0.0f});
        chw_.assign(static_cast<size_t>(n_), {0.0f, 0.0f});
        chy_ = chw_;
        chz_ = chw_;
        chx_ = chw_;
        acc_.assign(static_cast<size_t>(nout_), std::vector<std::complex<float>>(static_cast<size_t>(n_), {0.0f, 0.0f}));
        mag_.assign(static_cast<size_t>(bins_), 0.0f);
        for (auto* w : {&az_, &el_, &unitAz_, &unitEl_, &fromAz_, &fromEl_, &toAz_, &toEl_, &walk_})
            w->assign(static_cast<size_t>(bins_), 0.0f);
        ready_ = true;
    }

    static float wrapDeg(float x) { return x - 360.0f * std::floor((x + 180.0f) / 360.0f); }

    void frame(const Params& p) {
        const float m = morphCurve(p.curve, p.morph);
        const float thresh = std::pow(10.0f, p.threshold_db / 20.0f) * fullScale_;   // dB re a full-scale sine
        const float gain = std::pow(10.0f, p.gain_db / 20.0f);
        const float aziOff = p.aziA + (p.aziB - p.aziA) * m;
        const float elOff = p.elA + (p.elB - p.elA) * m;
        const float spread = p.spreadA + (p.spreadB - p.spreadA) * m;
        const float range = p.rangeA + (p.rangeB - p.rangeA) * m;
        const float rate = p.rateA + (p.rateB - p.rateA) * m;
        const float lo = std::exp2(std::log2(std::max(1.0f, p.loA)) * (1.0f - m) + std::log2(std::max(1.0f, p.loB)) * m);
        const float hi = std::exp2(std::log2(std::max(1.0f, p.hiA)) * (1.0f - m) + std::log2(std::max(1.0f, p.hiB)) * m);
        const float step = std::max(0.001f, rate) * hop_ / static_cast<float>(sr_);   // walk targets per frame
        const bool dir_from_bus = p.dir_amb && nin_ >= 4;
        const float df = static_cast<float>(sr_) / static_cast<float>(n_);

        // 1. analysis (up to W, Y, Z, X)
        for (int c = 0; c < nin_; ++c) {
            for (int i = 0; i < n_; ++i)
                spec_[static_cast<size_t>(i)] = {inbuf_[static_cast<size_t>(c)][static_cast<size_t>((wpos_ + i) % n_)] * win_[static_cast<size_t>(i)], 0.0f};
            fft_.transform(spec_.data(), false);
            if (c == 0) {
                for (int k = 0; k < bins_; ++k) {
                    mag_[static_cast<size_t>(k)] = std::abs(spec_[static_cast<size_t>(k)]);
                    chw_[static_cast<size_t>(k)] = spec_[static_cast<size_t>(k)];
                }
            } else if (c == 1) chy_ = spec_;
            else if (c == 2) chz_ = spec_;
            else if (c == 3) chx_ = spec_;
        }
        if (nin_ < 2) { chy_.assign(spec_.size(), {0.0f, 0.0f}); }
        // 2. the spectrum of each output channel, bin by bin
        for (auto& v : acc_) std::fill(v.begin(), v.end(), std::complex<float>(0.0f, 0.0f));
        float coeff[amb::kMaxChannels];
        for (int k = 0; k < bins_; ++k) {
            const float f = static_cast<float>(k) * df;
            float g = 1.0f;
            if (f < lo * 0.85f || f > hi * 1.15f) g = 0.0f;
            else if (f < lo) g = (f - lo * 0.85f) / (lo * 0.15f);
            else if (f > hi) g = (hi * 1.15f - f) / (hi * 0.15f);
            g = std::clamp(g, 0.0f, 1.0f);
            if (mag_[static_cast<size_t>(k)] < thresh || g <= 0.0f) continue;

            // direction from the intensity vector (ACN: W, Y, Z, X)
            float baz = az_[static_cast<size_t>(k)], bel = el_[static_cast<size_t>(k)];
            if (dir_from_bus) {
                const std::complex<float> w = chw_[static_cast<size_t>(k)];
                const std::complex<float> iy = std::conj(w) * chy_[static_cast<size_t>(k)];
                const std::complex<float> iz = std::conj(w) * chz_[static_cast<size_t>(k)];
                const std::complex<float> ix = std::conj(w) * chx_[static_cast<size_t>(k)];
                const float vx = ix.real(), vy = iy.real(), vz = iz.real();
                const float len = std::sqrt(vx * vx + vy * vy + vz * vz);
                if (len > 1e-9f) {
                    const float estAz = std::atan2(vy, vx) * 57.29577951308232f;
                    const float estEl = std::atan2(vz, std::sqrt(vx * vx + vy * vy)) * 57.29577951308232f;
                    // smoothed along the shortest arc (a rear source must not cross the front at +-180)
                    baz = wrapDeg(baz + wrapDeg(estAz - baz) * 0.35f);
                    bel = bel * 0.65f + estEl * 0.35f;
                }
                az_[static_cast<size_t>(k)] = baz;
                el_[static_cast<size_t>(k)] = bel;
                baz += aziOff;
                bel += elOff;
            } else {
                baz = aziOff;
                bel = elOff;
            }
            const size_t b = static_cast<size_t>(k);
            walk_[b] += step;
            if (walk_[b] >= 1.0f) {
                walk_[b] -= std::floor(walk_[b]);
                fromAz_[b] = toAz_[b];
                fromEl_[b] = toEl_[b];
                toAz_[b] = rng_.bi();
                toEl_[b] = rng_.bi();
            }
            const float s = walk_[b] * walk_[b] * (3.0f - 2.0f * walk_[b]);
            baz += range * (fromAz_[b] + (toAz_[b] - fromAz_[b]) * s) + spread * unitAz_[b];
            bel += range * (fromEl_[b] + (toEl_[b] - fromEl_[b]) * s) + spread * unitEl_[b];
            bel = std::clamp(bel, -90.0f, 90.0f);

            const int nch = amb::channelsForOrder(p.order);
            amb::evalSourceCoeffs(p.order, p.norm, false, 6.0f, 1.0f, baz, bel, 1.0f, coeff);
            const std::complex<float> v = chw_[b] * (g * gain);
            for (int c = 0; c < nout_ && c < nch; ++c) acc_[static_cast<size_t>(c)][static_cast<size_t>(k)] = v * coeff[c];
        }
        // Hermitian symmetry and inverse transform
        for (int c = 0; c < nout_; ++c) {
            for (int k = 1; k < bins_ - 1; ++k)
                acc_[static_cast<size_t>(c)][static_cast<size_t>(n_ - k)] = std::conj(acc_[static_cast<size_t>(c)][static_cast<size_t>(k)]);
            acc_[static_cast<size_t>(c)][0] = {acc_[static_cast<size_t>(c)][0].real(), 0.0f};
            acc_[static_cast<size_t>(c)][static_cast<size_t>(n_ / 2)] = {acc_[static_cast<size_t>(c)][static_cast<size_t>(n_ / 2)].real(), 0.0f};
            fft_.transform(acc_[static_cast<size_t>(c)].data(), true);
            const float sc = winNorm_ / static_cast<float>(n_);
            for (int i = 0; i < n_; ++i)
                outbuf_[static_cast<size_t>(c)][static_cast<size_t>(i)] += acc_[static_cast<size_t>(c)][static_cast<size_t>(i)].real() * win_[static_cast<size_t>(i)] * sc;
        }
    }

    Fft fft_;
    double sr_ = 48000.0;
    int nin_ = 4, nout_ = 4, n_ = 1024, hop_ = 256, bins_ = 513;
    bool ready_ = false;
    int wpos_ = 0, count_ = 0, qpos_ = 1 << 30, warm_ = 0;
    int seed_ = 12345;
    float winNorm_ = 1.0f, fullScale_ = 1.0f;
    std::vector<float> win_;
    std::vector<std::vector<float>> inbuf_, outbuf_, outq_;
    std::vector<std::complex<float>> spec_, chw_, chy_, chz_, chx_;
    std::vector<std::vector<std::complex<float>>> acc_;
    std::vector<float> mag_, az_, el_, unitAz_, unitEl_, fromAz_, fromEl_, toAz_, toEl_, walk_;
    grain::Rng rng_;
};

}  // namespace spectral
}  // namespace gramsci

#endif
