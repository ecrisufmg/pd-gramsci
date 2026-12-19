/**
 * @file gr_pitch.h
 * @brief Pitch shifting engines for gr.shift~ and gr.psola~ (no Pd or GUI dependencies)
 *
 * Four engines behind one interface, one instance per audio channel. Everything is allocated in prepare(), so
 * process() never allocates or locks.
 *
 *   Delay  granular delay line: two or four overlapping taps whose delay sweeps at the rate (1 - ratio)
 *   Wsola  waveform-similarity overlap-add: grains read at the pitch ratio, each one aligned by a bounded
 *          cross-correlation search against the continuation of the previous grain
 *   Pv     phase vocoder that moves the spectral peaks (with their regions of influence) to ratio * bin and
 *          rotates them to keep the phase coherent; the spectral envelope can be kept or moved separately
 *   Psola  time-domain pitch-synchronous overlap-add: a YIN tracker (or a given f0) places pitch marks, grains
 *          two periods long are laid out again at a spacing of period / ratio, so the formants stay
 *
 * The algorithms are standard ones from the literature (Moulines and Charpentier 1990 for PSOLA, Roelands and
 * Verhelst 1993 for WSOLA, Laroche and Dolson 1999 for the peak-shifting vocoder, de Cheveigne and Kawahara 2002
 * for YIN); the code is original. See NOTICE.md.
 */

#pragma once

#include "gr_conv.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace gramsci {
namespace pitch {

constexpr double kPi = 3.14159265358979323846;

enum class Mode { Delay = 0, Wsola = 1, Pv = 2, Psola = 3 };

// Settings that need new buffers: a change builds a new bank of engines outside the audio thread
struct Config {
    Mode mode = Mode::Delay;
    double sr = 48000.0;
    int max_block = 64;
    float window_ms = 30.0f;     // Delay, Wsola: grain length
    int taps = 2;                // Delay: 2 or 4
    float search_ms = 6.0f;      // Wsola: alignment search, plus and minus
    int fft = 2048;              // Pv: 1024, 2048, 4096
    float minf0 = 100.0f;        // Psola: lowest f0 followed (sets the latency)
    float maxf0 = 800.0f;        // Psola: highest f0 followed
};

// Settings that change at any time
struct Params {
    float formant = 1.0f;        // spectral envelope ratio asked for (1: formants as in the input)
    bool preserve = false;       // Pv: keep the envelope in place while the pitch moves (Psola always does)
    float mix = 1.0f;            // wet, 0..1
    float glide_ms = 20.0f;
    float lifter_ms = 1.5f;      // Pv: smoothness of the envelope
    float f0 = 0.0f;             // Psola: f0 of the input when known (Hz), 0 = detect
    float target = 0.0f;         // Psola: f0 wanted (Hz), 0 = use the ratio
    float threshold = 0.2f;      // Psola: YIN threshold of the voicing decision
    float gate_db = -60.0f;      // Psola: below this level the input counts as unvoiced
    bool bounded = true;         // Psola: grains of two input periods whatever the ratio, overlap sum never above 1
};

// ----------------------------------------------------------------------------------------------- helpers

inline int pow2Above(int64_t n) {
    int64_t p = 1;
    while (p < n) p <<= 1;
    return static_cast<int>(p);
}

inline float hermite(float xm1, float x0, float x1, float x2, float t) {
    const float c1 = 0.5f * (x1 - xm1);
    const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
    const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
    return ((c3 * t + c2) * t + c1) * t + x0;
}

// Circular history addressed by absolute sample index
class Ring {
public:
    void init(int64_t minimum) {
        v_.assign(static_cast<size_t>(pow2Above(std::max<int64_t>(minimum, 8))), 0.0f);
        mask_ = static_cast<int64_t>(v_.size()) - 1;
    }
    void clear() { std::fill(v_.begin(), v_.end(), 0.0f); }
    float& at(int64_t i) { return v_[static_cast<size_t>(i & mask_)]; }
    float get(int64_t i) const { return v_[static_cast<size_t>(i & mask_)]; }
    float cubic(double pos) const {
        const double fl = std::floor(pos);
        const int64_t i = static_cast<int64_t>(fl);
        return hermite(get(i - 1), get(i), get(i + 1), get(i + 2), static_cast<float>(pos - fl));
    }
    float linear(double pos) const {
        const double fl = std::floor(pos);
        const int64_t i = static_cast<int64_t>(fl);
        const float t = static_cast<float>(pos - fl);
        return get(i) + (get(i + 1) - get(i)) * t;
    }
    int64_t size() const { return static_cast<int64_t>(v_.size()); }

private:
    std::vector<float> v_;
    int64_t mask_ = 7;
};

// What an engine reports for display
struct Info {
    float f0 = 0.0f;
    bool voiced = false;
};

class Engine {
public:
    virtual ~Engine() = default;
    // delay in samples between input and output
    virtual int latency() const = 0;
    // `ratio` holds one value per sample (smoothed); `formant` is for the whole block
    virtual void process(const float* in, const float* ratio, float formant, float* out, int n, const Params& p) = 0;
    virtual void getInfo(Info&) const {}
};

// ----------------------------------------------------------------------------------------------- Delay

class DelayEngine : public Engine {
public:
    DelayEngine(const Config& c) {
        W_ = std::max(64.0, static_cast<double>(c.window_ms) * 0.001 * c.sr);
        taps_ = c.taps >= 4 ? 4 : 2;
        ring_.init(static_cast<int64_t>(W_) + 16);
        lat_ = static_cast<int>(W_ * 0.5) + 2;
    }
    int latency() const override { return lat_; }

    void process(const float* in, const float* ratio, float, float* out, int n, const Params&) override {
        for (int i = 0; i < n; ++i) {
            ring_.at(t_) = in[i];
            float sum = 0.0f;
            for (int k = 0; k < taps_; ++k) {
                double ph = phase_ + static_cast<double>(k) / taps_;
                if (ph >= 1.0) ph -= 1.0;
                const float g = 0.5f - 0.5f * std::cos(static_cast<float>(2.0 * kPi * ph));
                sum += g * ring_.cubic(static_cast<double>(t_) - (ph * W_ + 2.0));
            }
            out[i] = sum;
            // the delay of a tap grows by (1 - ratio) samples per sample
            phase_ += (1.0 - static_cast<double>(ratio[i])) / W_;
            phase_ -= std::floor(phase_);
            ++t_;
        }
    }

private:
    Ring ring_;
    double W_ = 1440.0;
    int taps_ = 2;
    int lat_ = 0;
    double phase_ = 0.0;
    int64_t t_ = 0;
};

// ----------------------------------------------------------------------------------------------- WSOLA

class WsolaEngine : public Engine {
public:
    explicit WsolaEngine(const Config& c) {
        W_ = std::max(64, static_cast<int>(c.window_ms * 0.001 * c.sr) & ~1);
        Hs_ = W_ / 2;
        S_ = std::max(2, static_cast<int>(c.search_ms * 0.001 * c.sr));
        // the grain of the newest ratio (up to 2) must lie inside what has been heard
        lat_ = static_cast<int>(1.5 * W_) + S_ + 8;
        in_.init(lat_ + 4 * W_ + S_ + c.max_block + 16);
        out_.init(4 * W_);
        win_.resize(static_cast<size_t>(W_));
        for (int j = 0; j < W_; ++j) win_[static_cast<size_t>(j)] = 0.5f - 0.5f * std::cos(static_cast<float>(2.0 * kPi * j / W_));
        tgt_.assign(static_cast<size_t>(Hs_ / kStepJ + 2), 0.0f);
        next_o_ = 0;
    }
    int latency() const override { return lat_; }

    void process(const float* in, const float* ratio, float, float* out, int n, const Params&) override {
        for (int i = 0; i < n; ++i) {
            in_.at(t_) = in[i];
            while (next_o_ <= t_) {
                grain(next_o_, std::clamp(ratio[i], 0.5f, 2.0f));
                next_o_ += Hs_;
            }
            out[i] = out_.get(t_);
            out_.at(t_) = 0.0f;
            ++t_;
        }
    }

private:
    static constexpr int kStepJ = 3;       // sample step of the correlation
    static constexpr int kStepD = 3;       // coarse step of the search

    // score of a candidate start: normalized cross-correlation with the wanted continuation
    float score(double start, float r, int count) const {
        double xy = 0.0, yy = 1e-9;
        for (int j = 0; j < count; ++j) {
            const float y = in_.linear(start + static_cast<double>(r) * j * kStepJ);
            xy += static_cast<double>(tgt_[static_cast<size_t>(j)]) * y;
            yy += static_cast<double>(y) * y;
        }
        return static_cast<float>(xy / std::sqrt(yy));
    }

    void grain(int64_t o, float r) {
        const double centre = static_cast<double>(o) + W_ * 0.5;
        const double nominal = centre - lat_ - 0.5 * r * W_;
        double start = nominal;
        if (have_prev_) {
            const int count = Hs_ / kStepJ;
            for (int j = 0; j < count; ++j)
                tgt_[static_cast<size_t>(j)] = in_.linear(prev_start_ + static_cast<double>(prev_r_) * (Hs_ + j * kStepJ));
            int best = 0;
            float best_score = -1e30f;
            for (int d = -S_; d <= S_; d += kStepD) {
                const float s = score(nominal + d, r, count);
                if (s > best_score) { best_score = s; best = d; }
            }
            int fine = best;
            for (int d = best - kStepD + 1; d < best + kStepD; ++d) {
                if (d < -S_ || d > S_ || d == best) continue;
                const float s = score(nominal + d, r, count);
                if (s > best_score) { best_score = s; fine = d; }
            }
            start = nominal + fine;
        }
        for (int j = 0; j < W_; ++j)
            out_.at(o + j) += win_[static_cast<size_t>(j)] * in_.cubic(start + static_cast<double>(r) * j);
        prev_start_ = start;
        prev_r_ = r;
        have_prev_ = true;
    }

    Ring in_, out_;
    std::vector<float> win_, tgt_;
    int W_ = 1200, Hs_ = 600, S_ = 288, lat_ = 0;
    int64_t t_ = 0, next_o_ = 0;
    double prev_start_ = 0.0;
    float prev_r_ = 1.0f;
    bool have_prev_ = false;
};

// ----------------------------------------------------------------------------------------------- Phase vocoder

class PvEngine : public Engine {
public:
    explicit PvEngine(const Config& c) {
        N_ = std::clamp(pow2Above(c.fft), 256, 8192);
        Ha_ = N_ / 4;
        B_ = N_ / 2 + 1;
        sr_ = c.sr;
        fft_.setup(N_);
        in_.init(N_ + c.max_block + 16);
        out_.init(2 * N_);
        win_.resize(static_cast<size_t>(N_));
        for (int i = 0; i < N_; ++i) win_[static_cast<size_t>(i)] = 0.5f - 0.5f * std::cos(static_cast<float>(2.0 * kPi * i / N_));
        X_.assign(static_cast<size_t>(N_), {0.0f, 0.0f});
        C_.assign(static_cast<size_t>(N_), {0.0f, 0.0f});
        mag_.assign(static_cast<size_t>(B_), 0.0f);
        ph_.assign(static_cast<size_t>(B_), 0.0f);
        phprev_.assign(static_cast<size_t>(B_), 0.0f);
        omega_.assign(static_cast<size_t>(B_), 0.0f);
        yre_.assign(static_cast<size_t>(B_), 0.0f);
        yim_.assign(static_cast<size_t>(B_), 0.0f);
        ymag_.assign(static_cast<size_t>(B_), 0.0f);
        env_.assign(static_cast<size_t>(B_), 0.0f);
        peaks_.reserve(static_cast<size_t>(B_ / 2 + 2));
        prev_peaks_.reserve(static_cast<size_t>(B_ / 2 + 2));
        bounds_.reserve(static_cast<size_t>(B_ / 2 + 2));
        lat_ = N_;
        scale_ = 1.0f / (static_cast<float>(N_) * 1.5f);
    }
    int latency() const override { return lat_; }

    void process(const float* in, const float* ratio, float formant, float* out, int n, const Params& p) override {
        for (int i = 0; i < n; ++i) {
            in_.at(t_) = in[i];
            if (++hop_count_ >= Ha_) {
                hop_count_ = 0;
                frame(t_ + 1, std::clamp(ratio[i], 0.25f, 4.0f), formant, p);
            }
            const int64_t s = t_ - lat_;
            out[i] = out_.get(s) * scale_;
            out_.at(s) = 0.0f;
            ++t_;
        }
    }

private:
    struct Peak { int bin; float phase; };

    static float wrap(float x) {
        const float two = static_cast<float>(2.0 * kPi);
        return x - two * std::round(x / two);
    }

    // smoothed log magnitude (real cepstrum, liftered) in env_
    void envelope(float lifter_ms, float peak_mag) {
        std::complex<float>* C = C_.data();
        const float floor = std::max(peak_mag * 1e-3f, 1e-7f);
        for (int k = 0; k < B_; ++k) C[k] = {std::log(std::max(mag_[static_cast<size_t>(k)], floor)), 0.0f};
        for (int k = 1; k < N_ / 2; ++k) C[N_ - k] = C[k];
        fft_.transform(C, true);
        const int L = std::clamp(static_cast<int>(lifter_ms * 0.001 * sr_), 4, N_ / 8);
        const float inv = 1.0f / static_cast<float>(N_);
        for (int q = 0; q < N_; ++q) {
            const int d = std::min(q, N_ - q);
            float g = 0.0f;
            if (d <= L) g = d > L * 3 / 4 ? 0.5f + 0.5f * std::cos(static_cast<float>(kPi * (d - L * 3 / 4) / (L - L * 3 / 4 + 1))) : 1.0f;
            C[q] = {C[q].real() * inv * g, 0.0f};
        }
        fft_.transform(C, false);
        for (int k = 0; k < B_; ++k) env_[static_cast<size_t>(k)] = C[k].real();
    }

    float envAt(float idx) const {
        if (idx <= 0.0f) return env_[0];
        if (idx >= static_cast<float>(B_ - 1)) return env_[static_cast<size_t>(B_ - 1)];
        const int i = static_cast<int>(idx);
        const float t = idx - static_cast<float>(i);
        return env_[static_cast<size_t>(i)] * (1.0f - t) + env_[static_cast<size_t>(i + 1)] * t;
    }

    void frame(int64_t end, float r, float formant, const Params& p) {
        const int64_t start = end - N_;
        for (int i = 0; i < N_; ++i) X_[static_cast<size_t>(i)] = {in_.get(start + i) * win_[static_cast<size_t>(i)], 0.0f};
        fft_.transform(X_.data(), false);
        float peak_mag = 0.0f;
        for (int k = 0; k < B_; ++k) {
            const float re = X_[static_cast<size_t>(k)].real(), im = X_[static_cast<size_t>(k)].imag();
            const float m = std::sqrt(re * re + im * im);
            mag_[static_cast<size_t>(k)] = m;
            ph_[static_cast<size_t>(k)] = std::atan2(im, re);
            peak_mag = std::max(peak_mag, m);
        }
        // instantaneous frequency of each bin, rad per sample
        const float step = static_cast<float>(2.0 * kPi / N_);
        for (int k = 0; k < B_; ++k) {
            const float expect = step * static_cast<float>(k) * static_cast<float>(Ha_);
            const float dev = wrap(ph_[static_cast<size_t>(k)] - phprev_[static_cast<size_t>(k)] - expect);
            omega_[static_cast<size_t>(k)] = step * static_cast<float>(k) + dev / static_cast<float>(Ha_);
        }
        std::memcpy(phprev_.data(), ph_.data(), static_cast<size_t>(B_) * sizeof(float));

        // peaks and their regions
        peaks_.clear();
        const float floor_mag = peak_mag * 1e-4f + 1e-9f;
        for (int k = 2; k < B_ - 2; ++k) {
            const float m = mag_[static_cast<size_t>(k)];
            if (m > floor_mag && m >= mag_[static_cast<size_t>(k - 1)] && m > mag_[static_cast<size_t>(k + 1)] &&
                m >= mag_[static_cast<size_t>(k - 2)] && m > mag_[static_cast<size_t>(k + 2)])
                peaks_.push_back({k, 0.0f});
        }
        std::fill(yre_.begin(), yre_.end(), 0.0f);
        std::fill(yim_.begin(), yim_.end(), 0.0f);
        std::fill(ymag_.begin(), ymag_.end(), 0.0f);

        // formant ratio of the result and the one the moved peaks bring along (r)
        const float F = p.preserve ? formant : r * formant;
        const bool reshape = std::fabs(std::log(F / r)) > 2e-3f && !peaks_.empty();
        if (reshape) envelope(p.lifter_ms, peak_mag);

        const size_t np = peaks_.size();
        bounds_.assign(np + 1, 0);
        for (size_t i = 0; i + 1 < np; ++i) {                  // lowest bin between two peaks
            int best = peaks_[i].bin + 1;
            float lowest = mag_[static_cast<size_t>(best)];
            for (int k = peaks_[i].bin + 1; k < peaks_[i + 1].bin; ++k)
                if (mag_[static_cast<size_t>(k)] < lowest) { lowest = mag_[static_cast<size_t>(k)]; best = k; }
            bounds_[i + 1] = best;
        }
        const float lobe_slope = static_cast<float>(kPi) * static_cast<float>(N_ - 1) / static_cast<float>(N_);
        for (size_t i = 0; i < np; ++i) {
            const int pbin = peaks_[i].bin;
            const int lo = i == 0 ? 0 : bounds_[i] + 1;
            const int hi = i + 1 == np ? B_ - 1 : bounds_[i + 1];
            const int q = static_cast<int>(std::lround(static_cast<float>(pbin) * r));
            const int shift = q - pbin;
            if (q < 0 || q >= B_) { peaks_[i].phase = 0.0f; continue; }
            const float w_new = r * omega_[static_cast<size_t>(pbin)];
            // follow the closest peak of the last frame; its bin phase moves with the frequency, and a bin further
            // along the lobe of a sinusoid is about pi behind
            int nearest = -1, nd = 3;
            for (size_t j = 0; j < prev_peaks_.size(); ++j) {
                const int d = std::abs(prev_peaks_[j].bin - q);
                if (d < nd) { nd = d; nearest = static_cast<int>(j); }
            }
            float phase;
            if (nearest >= 0) {
                const Peak& pp = prev_peaks_[static_cast<size_t>(nearest)];
                phase = pp.phase + w_new * static_cast<float>(Ha_) + lobe_slope * static_cast<float>(q - pp.bin);
            } else {
                phase = ph_[static_cast<size_t>(pbin)] + lobe_slope * static_cast<float>(shift);
            }
            phase = wrap(phase);
            peaks_[i].phase = phase;
            const float rot = phase - ph_[static_cast<size_t>(pbin)];
            const float cr0 = std::cos(rot), ci0 = std::sin(rot);
            for (int k = lo; k <= hi; ++k) {
                const int d = k + shift;
                if (d < 0 || d >= B_) continue;
                float gain = 1.0f;
                if (reshape) {
                    const float a = envAt(static_cast<float>(d) / F);
                    gain = std::exp(std::clamp(a - env_[static_cast<size_t>(k)], -3.5f, 3.5f));
                }
                const float m = mag_[static_cast<size_t>(k)] * gain;
                if (m <= ymag_[static_cast<size_t>(d)]) continue;      // the stronger of two colliding bins wins
                const float cr = cr0 * gain, ci = ci0 * gain;
                const float re = X_[static_cast<size_t>(k)].real(), im = X_[static_cast<size_t>(k)].imag();
                yre_[static_cast<size_t>(d)] = re * cr - im * ci;
                yim_[static_cast<size_t>(d)] = re * ci + im * cr;
                ymag_[static_cast<size_t>(d)] = m;
            }
        }
                // the peaks of this frame become those of the last one (phases at the bin of each peak as written)
        prev_peaks_.clear();
        for (const Peak& pk : peaks_) {
            const int q = static_cast<int>(std::lround(static_cast<float>(pk.bin) * r));
            if (q >= 0 && q < B_) prev_peaks_.push_back({q, pk.phase});
        }
        // back to the time domain
        for (int k = 0; k < B_; ++k) X_[static_cast<size_t>(k)] = {yre_[static_cast<size_t>(k)], yim_[static_cast<size_t>(k)]};
        X_[0] = {X_[0].real(), 0.0f};
        X_[static_cast<size_t>(N_ / 2)] = {X_[static_cast<size_t>(N_ / 2)].real(), 0.0f};
        for (int k = 1; k < N_ / 2; ++k) X_[static_cast<size_t>(N_ - k)] = std::conj(X_[static_cast<size_t>(k)]);
        fft_.transform(X_.data(), true);
        for (int i = 0; i < N_; ++i) out_.at(start + i) += X_[static_cast<size_t>(i)].real() * win_[static_cast<size_t>(i)];
    }

    gramsci::Fft fft_;
    Ring in_, out_;
    std::vector<float> win_, mag_, ph_, phprev_, omega_, yre_, yim_, ymag_, env_;
    std::vector<std::complex<float>> X_, C_;
    std::vector<Peak> peaks_, prev_peaks_;
    std::vector<int> bounds_;
    int N_ = 2048, Ha_ = 512, B_ = 1025, lat_ = 2048, hop_count_ = 0;
    double sr_ = 48000.0;
    float scale_ = 1.0f;
    int64_t t_ = 0;
};

// ----------------------------------------------------------------------------------------------- YIN pitch tracker

class YinTracker {
public:
    void prepare(double sr, float minf0, float maxf0) {
        sr_ = sr;
        dec_ = std::max(1, static_cast<int>(sr / 12000.0 + 0.5));
        const double srd = sr / dec_;
        tau_min_ = std::max(2, static_cast<int>(std::floor(srd / maxf0)));
        tau_max_ = std::max(tau_min_ + 4, static_cast<int>(std::ceil(srd / minf0)) + 1);
        W_ = tau_max_;
        need_ = W_ + tau_max_ + 2;
        dring_.init(need_ + 8);
        lin_.assign(static_cast<size_t>(need_), 0.0f);
        d_.assign(static_cast<size_t>(tau_max_ + 2), 0.0f);
        dn_.assign(static_cast<size_t>(tau_max_ + 2), 1.0f);
        raw_.init(static_cast<int64_t>(3 * tau_max_ + 16) * dec_ + 64);
        scratch_.reserve(static_cast<size_t>(2 * (dec_ + 2) + 1));
        hop_ = std::max(32, static_cast<int>(0.004 * sr));
        T_ = static_cast<float>(sr / 200.0);
    }

    void push(float x, float threshold, float gate_db) {
        raw_.at(t_) = x;
        ++t_;
        acc_ += x;
        if (++dc_ >= dec_) {
            dring_.at(nd_++) = acc_ / static_cast<float>(dec_);
            acc_ = 0.0f;
            dc_ = 0;
        }
        if (++hc_ >= hop_) {
            hc_ = 0;
            analyze(threshold, gate_db);
        }
    }

    float period() const { return T_; }           // samples, valid when voiced
    bool voiced() const { return voiced_; }
    float confidence() const { return conf_; }

private:
    void analyze(float threshold, float gate_db) {
        if (nd_ < need_) { voiced_ = false; return; }
        for (int i = 0; i < need_; ++i) lin_[static_cast<size_t>(i)] = dring_.get(nd_ - need_ + i);
        double energy = 0.0;
        for (int i = need_ - W_; i < need_; ++i) energy += static_cast<double>(lin_[static_cast<size_t>(i)]) * lin_[static_cast<size_t>(i)];
        energy /= W_;
        if (10.0 * std::log10(energy + 1e-12) < static_cast<double>(gate_db)) { voiced_ = false; conf_ = 0.0f; return; }
        // difference function and its cumulative mean normalization
        double running = 0.0;
        dn_[0] = 1.0f;
        for (int tau = 1; tau <= tau_max_; ++tau) {
            double s = 0.0;
            for (int j = 0; j < W_; ++j) {
                const double df = static_cast<double>(lin_[static_cast<size_t>(j)]) - lin_[static_cast<size_t>(j + tau)];
                s += df * df;
            }
            d_[static_cast<size_t>(tau)] = static_cast<float>(s);
            running += s;
            dn_[static_cast<size_t>(tau)] = running > 1e-12 ? static_cast<float>(s * tau / running) : 1.0f;
        }
        int best = -1;
        for (int tau = tau_min_; tau < tau_max_; ++tau) {
            if (dn_[static_cast<size_t>(tau)] < threshold) {
                while (tau + 1 < tau_max_ && dn_[static_cast<size_t>(tau + 1)] < dn_[static_cast<size_t>(tau)]) ++tau;
                best = tau;
                break;
            }
        }
        if (best < 0) {                                      // no dip under the threshold: the lowest, if still deep
            float lowest = 1e30f;
            for (int tau = tau_min_; tau < tau_max_; ++tau)
                if (dn_[static_cast<size_t>(tau)] < lowest) { lowest = dn_[static_cast<size_t>(tau)]; best = tau; }
            if (lowest > threshold * 1.6f) { voiced_ = false; conf_ = std::max(0.0f, 1.0f - lowest); return; }
        }
        // refine on the decimated and then on the full-rate signal
        const float a = dn_[static_cast<size_t>(best - 1)], b = dn_[static_cast<size_t>(best)], c = dn_[static_cast<size_t>(best + 1)];
        const float den = a - 2.0f * b + c;
        float tau_f = static_cast<float>(best) + (den > 1e-9f ? 0.5f * (a - c) / den : 0.0f);
        const int centre = static_cast<int>(std::lround(tau_f * dec_));
        const int span = dec_ + 2;
        const int Wr = std::max(64, W_ * dec_);
        float best_raw = tau_f * dec_;
        {
            float lowest = 1e30f;
            int best_l = centre;
            const int count = 2 * span + 1;
            scratch_.assign(static_cast<size_t>(count), 0.0f);
            for (int L = std::max(2, centre - span); L <= centre + span; ++L) {
                double s = 0.0;
                for (int j = 0; j < Wr; ++j) {
                    const int64_t i = t_ - 1 - j;
                    const double df = static_cast<double>(raw_.get(i)) - raw_.get(i - L);
                    s += df * df;
                }
                scratch_[static_cast<size_t>(L - centre + span)] = static_cast<float>(s);
                if (s < lowest) { lowest = static_cast<float>(s); best_l = L; }
            }
            best_raw = static_cast<float>(best_l);
            const int bi = best_l - centre + span;
            if (bi > 0 && bi < count - 1) {
                const float ea = scratch_[static_cast<size_t>(bi - 1)], eb = scratch_[static_cast<size_t>(bi)], ec = scratch_[static_cast<size_t>(bi + 1)];
                const float dd = ea - 2.0f * eb + ec;
                if (dd > 1e-12f) best_raw += 0.5f * (ea - ec) / dd;
            }
        }
        const float T = std::clamp(best_raw, static_cast<float>(tau_min_ * dec_), static_cast<float>(tau_max_ * dec_));
        conf_ = std::clamp(1.0f - b, 0.0f, 1.0f);
        // a sudden jump to another octave with little confidence is not believed
        if (voiced_ && conf_ < 0.7f && (T > 1.7f * T_ || T < 0.6f * T_)) { return; }
        T_ = T;
        voiced_ = true;
    }

    double sr_ = 48000.0;
    int dec_ = 4, tau_min_ = 12, tau_max_ = 120, W_ = 120, need_ = 242, hop_ = 192, dc_ = 0, hc_ = 0;
    int64_t nd_ = 0, t_ = 0;
    float acc_ = 0.0f, T_ = 240.0f, conf_ = 0.0f;
    bool voiced_ = false;
    Ring dring_, raw_;
    std::vector<float> lin_, d_, dn_, scratch_;
};

// ----------------------------------------------------------------------------------------------- PSOLA

class PsolaEngine : public Engine {
public:
    explicit PsolaEngine(const Config& c) {
        sr_ = c.sr;
        Tmax_ = sr_ / std::max(20.0f, c.minf0);
        Tu_ = std::max(64.0, 0.007 * sr_);
        D_ = static_cast<int>(std::ceil(4.0 * std::max(Tmax_, Tu_ * 1.5))) + 64;
        in_.init(static_cast<int64_t>(2 * D_ + 4 * Tmax_) + 4096);
        acc_.init(static_cast<int64_t>(6 * Tmax_) + 2048);
        wsum_.init(static_cast<int64_t>(6 * Tmax_) + 2048);
        marks_.assign(256, {});
        trk_.prepare(sr_, c.minf0, c.maxf0);
        Tmin_ = sr_ / std::max(c.minf0 + 10.0f, c.maxf0);
    }
    int latency() const override { return D_; }

    void getInfo(Info& i) const override {
        i.voiced = voiced_;
        i.f0 = voiced_ ? static_cast<float>(sr_ / Tc_) : 0.0f;
    }

    void process(const float* in, const float* ratio, float formant, float* out, int n, const Params& p) override {
        int done = 0;
        while (done < n) {
            const int m = std::min(kSub, n - done);
            for (int i = 0; i < m; ++i) {
                in_.at(t_ + i) = in[done + i];
                if (p.f0 <= 0.0f) trk_.push(in[done + i], p.threshold, p.gate_db);
            }
            t_ += m;
            updatePitch(p);
            makeMarks();
            synthesize(ratio[done + m - 1], formant, p, t_ - m);
            for (int i = 0; i < m; ++i) {
                const int64_t u = t_ - m + i;
                const float w = wsum_.get(u);
                out[done + i] = acc_.get(u) / (p.bounded ? std::max(w, 1.0f) : std::max(w, 0.3f));
                acc_.at(u) = 0.0f;
                wsum_.at(u) = 0.0f;
            }
            done += m;
        }
    }

private:
    static constexpr int kSub = 16;
    struct Mark { double pos = 0.0; float T = 0.0f; bool voiced = false; };

    void updatePitch(const Params& p) {
        if (p.f0 > 0.0f) {
            Tc_ = static_cast<float>(std::clamp<double>(sr_ / p.f0, Tmin_, Tmax_));
            voiced_ = true;
            vcount_ = 4;
            return;
        }
        if (trk_.voiced()) {
            vcount_ = std::min(vcount_ + 1, 4);
            Tc_ = trk_.period();
        } else {
            vcount_ = std::max(vcount_ - 1, 0);
        }
        if (vcount_ >= 2) voiced_ = true;
        else if (vcount_ == 0) voiced_ = false;
    }

    float smooth(int64_t i) const { return 0.25f * in_.get(i - 1) + 0.5f * in_.get(i) + 0.25f * in_.get(i + 1); }

    const Mark& markAt(int64_t k) const { return marks_[static_cast<size_t>(k % static_cast<int64_t>(marks_.size()))]; }

    void pushMark(double pos, float T, bool voiced) {
        Mark& m = marks_[static_cast<size_t>(nmarks_ % static_cast<int64_t>(marks_.size()))];
        m.pos = pos;
        m.T = T;
        m.voiced = voiced;
        ++nmarks_;
    }

    void makeMarks() {
        for (int guard = 0; guard < 16; ++guard) {
            const bool have = nmarks_ > 0;
            const Mark last = have ? markAt(nmarks_ - 1) : Mark{0.0, static_cast<float>(Tu_), false};
            if (!voiced_) {
                const double pos = have ? last.pos + (last.voiced ? Tu_ : static_cast<double>(last.T)) : 0.0;
                if (pos + Tu_ > static_cast<double>(t_) - 2) return;
                pushMark(pos, static_cast<float>(Tu_), false);
                pol_ = 0.0f;
                continue;
            }
            const float Tc = Tc_;
            const bool follow = have && last.voiced;
            const double pred = last.pos + (follow ? Tc : Tc);
            const double half = follow ? 0.25 * Tc : 0.5 * Tc;
            if (pred + half + 3.0 > static_cast<double>(t_) - 2) return;
            const int64_t lo = static_cast<int64_t>(std::ceil(pred - half)), hi = static_cast<int64_t>(std::floor(pred + half));
            if (pol_ == 0.0f) {                              // polarity of the stronger peak around here
                float up = 0.0f, down = 0.0f;
                for (int64_t i = lo - static_cast<int64_t>(Tc * 0.5f); i <= hi + static_cast<int64_t>(Tc * 0.5f); ++i) {
                    up = std::max(up, smooth(i));
                    down = std::max(down, -smooth(i));
                }
                pol_ = up >= down ? 1.0f : -1.0f;
            }
            int64_t best = lo;
            float best_v = -1e30f;
            for (int64_t i = lo; i <= hi; ++i) {
                const float v = pol_ * smooth(i);
                if (v > best_v) { best_v = v; best = i; }
            }
            double pos = static_cast<double>(best);
            const float a = pol_ * smooth(best - 1), b = best_v, c = pol_ * smooth(best + 1);
            const float den = a - 2.0f * b + c;
            if (den < -1e-9f && best > lo && best < hi) pos += 0.5f * (a - c) / den;
            if (pos < last.pos + 0.5 * Tc) pos = last.pos + 0.5 * Tc;
            pushMark(pos, Tc, true);
        }
    }

    void synthesize(float ratio, float formant, const Params& p, int64_t frontier) {
        if (nmarks_ < 2) return;
        if (!started_) {
            started_ = true;
            s_next_ = markAt(0).pos + D_;
        }
        const double tnow = static_cast<double>(t_);
        for (int guard = 0; guard < 8; ++guard) {
            const double target = s_next_ - D_;
            // nearest analysis mark
            int64_t k = nmarks_ - 1;
            double bd = std::fabs(markAt(k).pos - target);
            for (int64_t j = nmarks_ - 2; j >= 0 && j > nmarks_ - 64; --j) {
                const double d = std::fabs(markAt(j).pos - target);
                if (d < bd) { bd = d; k = j; } else if (markAt(j).pos < target) break;
            }
            const Mark mk = markAt(k);
            const double Ta = mk.T;
            double Ts = Ta;
            float eff = 1.0f;
            if (mk.voiced) {
                eff = p.target > 0.0f ? static_cast<float>(Ta * p.target / sr_) : ratio;
                eff = std::clamp(eff, 0.5f, 2.0f);
                Ts = Ta / eff;
            }
            const double Th = p.bounded ? Ta : std::max(Ta, Ts);
            if (s_next_ - Th >= tnow) return;               // not yet needed
            float phi = std::clamp(p.preserve ? formant : (mk.voiced ? eff : 1.0f) * formant, 0.5f, 2.0f);
            const double room = static_cast<double>(D_) - 12.0 - Th;
            if (Th * phi > room) phi = static_cast<float>(std::max(0.25, room / Th));
            const int64_t si = static_cast<int64_t>(std::floor(s_next_));
            const double frac = s_next_ - static_cast<double>(si);
            const int half = static_cast<int>(std::ceil(Th));
            for (int nn = -half; nn <= half; ++nn) {
                if (si + nn < frontier) continue;              // already played
                const double rel = static_cast<double>(nn) - frac;
                const double u = rel / Th;
                if (u <= -1.0 || u >= 1.0) continue;
                const float w = 0.5f + 0.5f * std::cos(static_cast<float>(kPi * u));
                const double src = mk.pos + rel * phi;
                acc_.at(si + nn) += w * in_.cubic(src);
                wsum_.at(si + nn) += w;
            }
            s_next_ += Ts;
        }
    }

    double sr_ = 48000.0, Tmax_ = 480.0, Tmin_ = 60.0, Tu_ = 336.0;
    int D_ = 2000;
    Ring in_, acc_, wsum_;
    YinTracker trk_;
    std::vector<Mark> marks_;
    int64_t nmarks_ = 0, t_ = 0;
    float Tc_ = 240.0f, pol_ = 0.0f;
    bool voiced_ = false, started_ = false;
    int vcount_ = 0;
    double s_next_ = 0.0;
};

// ----------------------------------------------------------------------------------------------- Voice

// One channel: the engine, the smoothing of the settings and the dry signal, delayed to match
class Voice {
public:
    Voice(const Config& c, std::unique_ptr<Engine> e) : engine_(std::move(e)) {
        sr_ = c.sr;
        lat_ = engine_->latency();
        dry_.init(lat_ + c.max_block + 8);
        ratio_.assign(static_cast<size_t>(std::max(c.max_block, 1)), 1.0f);
        wet_.assign(static_cast<size_t>(std::max(c.max_block, 1)), 0.0f);
    }

    int latency() const { return lat_; }
    void getInfo(Info& i) const { engine_->getInfo(i); }

    // `ratio` is the pitch ratio wanted, `unity` true when nothing is changed (the dry signal is then heard)
    void process(const float* in, float* out, int n, float ratio, bool unity, const Params& p) {
        const float lt = std::log2(std::clamp(ratio, 0.05f, 20.0f));
        const float ft = std::log2(std::clamp(p.formant, 0.25f, 4.0f));
        const float a = p.glide_ms <= 0.0f ? 1.0f : 1.0f - std::exp(-1.0f / std::max(1.0f, p.glide_ms * 0.001f * static_cast<float>(sr_)));
        const float ad = 1.0f - std::exp(-1.0f / std::max(1.0f, 0.008f * static_cast<float>(sr_)));
        if (first_) { lr_ = lt; lf_ = ft; first_ = false; }
        float* r = ratio_.data();
        for (int i = 0; i < n; ++i) {
            lr_ += a * (lt - lr_);
            r[i] = std::exp2(lr_);
        }
        lf_ += (1.0f - std::pow(1.0f - a, static_cast<float>(n))) * (ft - lf_);
        engine_->process(in, r, std::exp2(lf_), wet_.data(), n, p);
        const float mix = std::clamp(p.mix, 0.0f, 1.0f);
        for (int i = 0; i < n; ++i) {
            dry_.at(t_) = in[i];
            const float d = dry_.get(t_ - lat_);
            dw_ += ad * ((unity ? 1.0f : 0.0f) - dw_);
            const float w = d * dw_ + wet_[static_cast<size_t>(i)] * (1.0f - dw_);
            out[i] = d + (w - d) * mix;
            ++t_;
        }
    }

private:
    std::unique_ptr<Engine> engine_;
    Ring dry_;
    std::vector<float> ratio_, wet_;
    double sr_ = 48000.0;
    int lat_ = 0;
    int64_t t_ = 0;
    float lr_ = 0.0f, lf_ = 0.0f, dw_ = 0.0f;
    bool first_ = true;
};

inline std::unique_ptr<Engine> makeEngine(const Config& c) {
    switch (c.mode) {
        case Mode::Wsola: return std::unique_ptr<Engine>(new WsolaEngine(c));
        case Mode::Pv: return std::unique_ptr<Engine>(new PvEngine(c));
        case Mode::Psola: return std::unique_ptr<Engine>(new PsolaEngine(c));
        default: return std::unique_ptr<Engine>(new DelayEngine(c));
    }
}

// The engines of all channels, built outside the audio thread and swapped in whole
struct Bank {
    Config config;
    int channels = 0;
    std::vector<std::unique_ptr<Voice>> voices;
    Bank(const Config& c, int ch) : config(c), channels(ch) {
        for (int i = 0; i < ch; ++i) voices.emplace_back(new Voice(c, makeEngine(c)));
    }
    int latency() const { return voices.empty() ? 0 : voices[0]->latency(); }
};

}  // namespace pitch
}  // namespace gramsci
