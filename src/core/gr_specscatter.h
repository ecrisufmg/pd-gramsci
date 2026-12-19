/**
 * @file gr_specscatter.h
 * @brief Spectral scatterer: finds the sinusoidal peaks of a mono signal (FFT or multi-resolution CQT), follows them
 *        as partial tracks and resynthesizes every partial as its own sine, chopped into grains and thrown to a
 *        direction of its own (Ambisonics or stereo).
 *
 * No GUI. Pipeline, once per analysis hop:
 *   1. Spectrum. FFT mode: one Hann window of N samples. CQT mode: one window per size (1024 .. N), and every bin of a
 *      log-frequency axis (3 bins per semitone) uses the shortest window whose main lobe fits in a semitone.
 *   2. Peaks, in the spirit of sigmund~: local maxima that stand "peak-like" (power above 0.6 x the sum of the bins
 *      two away on each side), at most `range` dB under the strongest, masked by the stronger ones (1 / (1 + d^4)),
 *      refined by parabolic interpolation of the log magnitude. In CQT mode the log axis only chooses the peaks; frequency
 *      and amplitude come from the window of that bin, so they are as exact as in FFT mode.
 *   3. Tracks: each peak continues the closest track (within `track` cents) or starts a new one; a track without a peak
 *      fades out. Frequency and amplitude glide to the new values over about one hop.
 * Per track, every audio block:
 *   - a gate alternates grains (on, mean `grain` ms) and silences (mean such that the fraction of time off is
 *     `crumble`), both multiplied by the macro `disint` (0 = chord intact, 1 = fully scattered);
 *   - every grain draws a new direction around the home (azi, ele) within `spread` x disint degrees, by rule:
 *     random (cap of the sphere), pitch (azimuth by pitch class, elevation by octave) or orbit (start + drift);
 *   - every grain also draws a distance (rho - dn .. rho + up, each x disint, the cues of gr.amb.enc~: inner panning inside the sphere,
 *     1/r^k outside) and an envelope: shape -1..1 goes from reverse percussive through hann to percussive;
 *   - the sine is encoded with the spherical harmonics of the direction (SN3D, ACN) or panned with constant power.
 * The input delayed by the latency can be added at the home direction (`dry`), because a sum of sines leaves out what
 * has no peak (air, attack noise).
 *
 * Cost grows with tracks x channels: order 3 with 48 partials is light, order 7 with 128 is heavy.
 */
#ifndef GR_SPECSCATTER_H
#define GR_SPECSCATTER_H

#include "gr_amb.h"
#include "gr_conv.h"
#include "gr_grain.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <vector>

namespace gramsci {
namespace specscatter {

constexpr int kMaxTracks = 128;
constexpr float kMaxDelayMs = 20000.0f;
constexpr int kRingBits = 16;
constexpr int kRing = 1 << kRingBits;       // 65536: holds a 32768 window plus the latency of the dry path
constexpr float kPi = 3.14159265358979323846f;

enum Mode { kFft = 0, kCqt = 1 };
enum Scatter { kRandom = 0, kPitch = 1, kOrbit = 2 };

struct Params {
    float hop_ms = 20.0f;            // analysis hop
    float start_deg = -1.0f;         // radius around the home where a grain starts (-1: it starts at its arrival point)
    int npart = 48;                  // most partials followed at once (1..128)
    float range_db = 50.0f;          // peaks at most this far under the strongest of the frame
    float fmin = 40.0f, fmax = 12000.0f;
    float track_cents = 50.0f;       // tolerance to continue a track
    float crumble = 0.6f;            // fraction of time a partial is silent at disint = 1
    float grain_ms = 120.0f;         // mean duration of a grain
    float fade_ms = 20.0f;           // fade in/out of a grain
    float glide_ms = 80.0f;          // glide of the direction between grains while the partial keeps sounding
    float spread = 180.0f;           // degrees around the home at disint = 1
    float drift = 0.0f;              // degrees per second of azimuth motion within a grain (random sign)
    int scatter = kRandom;
    float azi = 0.0f, ele = 0.0f;    // home direction
    float rho = 1.0f;                // home distance (the convention of gr.amb.enc~: 1 = on the sphere, <1 inside, >1 outside)
    float rho_dn = 0.0f, rho_up = 0.0f;  // random distance range below / above rho (the axis), scaled by the macro
    bool dist = true;                // distance cues (inner panning and 1/r^k outside), as in gr.amb.enc~
    float rolloff_db = 6.0f;         // outside the sphere: dB per doubling of the distance
    float shape = 0.0f;              // grain envelope: -1 reverse percussive .. 0 hann .. 1 percussive
    float depth = 1.0f;              // how much of the envelope shows at disint 1 (0: the old rectangular grains)
    float disint = 1.0f;             // macro 0..1
    float tilt = 0.0f;               // -1..1: >0 the highs disintegrate first, <0 the lows (500 Hz is neutral)
    float dry_db = -120.0f;          // input at the home direction (<= -100: off)
    float gain_db = 0.0f;
    float a4 = 442.0f;               // reference pitch (the bandoneon of the piece is at 442 Hz)
    int seed = 12345;
};

struct Peak {
    float f = 0.0f;
    float a = 0.0f;                  // linear amplitude of the sine
};

class Engine {
public:
    // order < 0: stereo (2 channels, constant-power pan by the lateral component of the direction)
    // maxdelay_ms (fixed here): the memory of the partials = the longest a grain may come after the moment it
    // happened (at disint 1; the macro scales the delay actually drawn, a new one for every grain)
    void init(double sr, int order, int fft, int mode, float a4 = 442.0f, float maxdelay_ms = 0.0f) {
        maxdelay_ms_ = std::clamp(maxdelay_ms, 0.0f, kMaxDelayMs);
        hist_n_ = 8;
        while (hist_n_ < static_cast<int>(maxdelay_ms_ / 5.0f) + 6) hist_n_ <<= 1;     // hops of 5 ms at the shortest
        if (maxdelay_ms_ <= 0.5f) hist_n_ = 8;
        a4_ = std::clamp(a4, 400.0f, 480.0f);
        sr_ = sr > 1000.0 ? sr : 48000.0;
        order_ = order;
        nch_ = order < 0 ? 2 : amb::channelsForOrder(std::min(order, amb::kMaxOrder));
        mode_ = mode;
        int n = 1024;
        while (n < fft && n < 32768) n <<= 1;
        fft_ = n;
        buildSizes();
        buildLog();
        ring_.assign(static_cast<size_t>(kRing), 0.0f);
        peaks_.reserve(512);
        cand_.reserve(2048);
        acc_.reserve(512);
        taken_.assign(static_cast<size_t>(kMaxTracks), 0);
        hist_f_.assign(static_cast<size_t>(kMaxTracks) * static_cast<size_t>(hist_n_), 0.0f);
        hist_a_.assign(static_cast<size_t>(kMaxTracks) * static_cast<size_t>(hist_n_), 0.0f);
        hist_id_.assign(static_cast<size_t>(kMaxTracks) * static_cast<size_t>(hist_n_), 0);
        hh_ = 0;
        scratch_.assign(static_cast<size_t>(kMaxBlock), 0.0f);
        gprev_.assign(static_cast<size_t>(kMaxTracks) * static_cast<size_t>(nch_), 0.0f);
        coef_.assign(static_cast<size_t>(std::max(nch_, 2)), 0.0f);
        dryprev_.assign(static_cast<size_t>(nch_), 0.0f);
        seed_ = 12345;
        reset();
    }

    void reset() {
        std::fill(ring_.begin(), ring_.end(), 0.0f);
        wpos_ = 0;
        since_ = 1 << 30;           // the first analysis as soon as the window is full
        filled_ = 0;
        for (auto& t : tr_) t = Track();
        std::fill(hist_f_.begin(), hist_f_.end(), 0.0f);
        std::fill(hist_a_.begin(), hist_a_.end(), 0.0f);
        std::fill(hist_id_.begin(), hist_id_.end(), static_cast<uint16_t>(0));
        hh_ = 0;
        std::fill(gprev_.begin(), gprev_.end(), 0.0f);
        std::fill(dryprev_.begin(), dryprev_.end(), 0.0f);
        rng_.seed(static_cast<uint32_t>(seed_));
        npeaks_ = 0;
    }

    int channels() const { return nch_; }
    int latency() const { return fft_ / 2; }
    int window() const { return fft_; }
    int alive() const { return alive_; }
    int active() const { return active_; }
    const std::vector<Peak>& peaks() const { return peaks_; }

    // snapshot for the display (unit direction and level 0..1 of every slot); racy on purpose, it only draws
    int slots() const { return kMaxTracks; }
    float slotX(int i) const { return tr_[static_cast<size_t>(i)].vx; }
    float slotY(int i) const { return tr_[static_cast<size_t>(i)].vy; }
    float slotZ(int i) const { return tr_[static_cast<size_t>(i)].vz; }
    float slotLevel(int i) const {
        const Track& t = tr_[static_cast<size_t>(i)];
        return t.alive ? t.shown : 0.0f;
    }
    float slotRho(int i) const { return tr_[static_cast<size_t>(i)].rho; }
    float slotFreq(int i) const { return tr_[static_cast<size_t>(i)].f; }
    float slotEnv(int i) const { return tr_[static_cast<size_t>(i)].env; }
    float slotShaped(int i) const { return tr_[static_cast<size_t>(i)].shaped; }
    float slotTleft(int i) const { return tr_[static_cast<size_t>(i)].tleft; }
    float slotGlen(int i) const { return tr_[static_cast<size_t>(i)].glen; }
    float slotAmp(int i) const { return tr_[static_cast<size_t>(i)].a; }
    bool slotAlive(int i) const { return tr_[static_cast<size_t>(i)].alive; }
    bool slotOn(int i) const { return tr_[static_cast<size_t>(i)].env > 0.05f; }

    void process(const float* in, float* const* out, int nout, int n, const Params& p) {
        if (nch_ <= 0 || n <= 0) return;
        n = std::min(n, kMaxBlock);
        const int nc = std::min(nout, nch_);
        if (p.seed != seed_) { seed_ = p.seed; rng_.seed(static_cast<uint32_t>(seed_)); }
        // the input first: Pd may hand the same buffer to an input and an output
        for (int i = 0; i < n; ++i) ring_[static_cast<size_t>((wpos_ + i) & (kRing - 1))] = in ? in[i] : 0.0f;
        for (int c = 0; c < nc; ++c) std::fill(out[c], out[c] + n, 0.0f);
        wpos_ = (wpos_ + n) & (kRing - 1);
        filled_ = std::min(filled_ + n, 1 << 30);
        since_ += n;
        const int hop = std::max(64, static_cast<int>(p.hop_ms * 0.001f * static_cast<float>(sr_)));
        hop_ = hop;
        if (filled_ >= fft_ && since_ >= hop) {
            since_ = 0;
            analyse(p);
        }
        synth(out, nc, n, p);
        dry(out, nc, n, p);
        const float g = std::pow(10.0f, p.gain_db * 0.05f);
        if (g != 1.0f)
            for (int c = 0; c < nc; ++c)
                for (int i = 0; i < n; ++i) out[c][i] *= g;
    }

private:
    static constexpr int kMaxBlock = 4096;
    static constexpr int kBps = 3;                // log bins per semitone
    static constexpr int kMidiLo = 24, kMidiHi = 127;

    struct Size {
        int n = 0;
        Fft fft;
        std::vector<float> win;
        std::vector<float> pw;                    // power, n/2 + 1
        float sumw = 0.0f;
    };

    struct Track {
        bool alive = false;
        bool dying = false;                       // no peak follows it any more (it may still be heard, delayed)
        uint32_t die_hop = 0;
        uint16_t id = 0;                          // told apart from the next partial that takes the slot
        int lag = 0;                              // analyses back in time this grain plays
        int miss = 0;
        float f = 0.0f, a = 0.0f, ft = 0.0f, at = 0.0f;
        double ph = 0.0;
        // gate and direction
        bool on = true;
        float tleft = 0.0f;                       // samples to the next change
        float env = 0.0f;
        float elapsed = 0.0f;                     // seconds in this grain
        float pickAz = 0.0f, pickEl = 0.0f, driftv = 0.0f;
        float rho = 1.0f, pickRho = 1.0f, glen = 1.0f;
        float vx = 1.0f, vy = 0.0f, vz = 0.0f;
        bool fresh = true;
        float shown = 0.0f;
        float shaped = 1.0f;                      // the grain envelope, for the display and the tests
        float glenShown = 1.0f;
    };

    // ------------------------------------------------------------------ setup
    void buildSizes() {
        sizes_.clear();
        if (mode_ == kFft) {
            sizes_.emplace_back();
            setupSize(sizes_.back(), fft_);
        } else {
            sizes_.reserve(8);
            for (int n = 1024; n <= fft_; n <<= 1) {
                sizes_.emplace_back();
                setupSize(sizes_.back(), n);
            }
        }
        cbuf_.assign(static_cast<size_t>(fft_), std::complex<float>());
    }

    void setupSize(Size& s, int n) {
        s.n = n;
        s.fft.setup(n);
        s.win.resize(static_cast<size_t>(n));
        s.sumw = 0.0f;
        for (int i = 0; i < n; ++i) {
            const double a = 2.0 * 3.14159265358979323846 * i / n;
            s.win[static_cast<size_t>(i)] = static_cast<float>(0.5 - 0.5 * std::cos(a));
            s.sumw += s.win[static_cast<size_t>(i)];
        }
        s.pw.assign(static_cast<size_t>(n / 2 + 1), 0.0f);
    }

    // the log-frequency axis of the CQT mode: weights of the FFT power of the right window in each bin
    void buildLog() {
        off_.clear(); len_.clear(); sz_.clear(); idx_.clear(); wt_.clear(); lf_.clear();
        if (mode_ != kCqt) { nk_ = 0; return; }
        const double semi = std::pow(2.0, 1.0 / 12.0) - 1.0;
        const int total = (kMidiHi - kMidiLo) * kBps + 1;
        for (int k = 0; k < total; ++k) {
            const double midi = kMidiLo + static_cast<double>(k) / kBps;
            const double f = a4_ * std::pow(2.0, (midi - 69.0) / 12.0);
            if (f > 0.46 * sr_) break;
            int j = static_cast<int>(sizes_.size()) - 1;
            for (int q = 0; q < static_cast<int>(sizes_.size()); ++q)
                if (4.0 * sr_ / sizes_[static_cast<size_t>(q)].n <= f * semi) { j = q; break; }
            const int n = sizes_[static_cast<size_t>(j)].n;
            const double fb = f * n / sr_;
            const double hw = std::max(0.25 * semi * f * n / sr_, 1.5);
            const int b0 = std::max(1, static_cast<int>(std::ceil(fb - hw)));
            const int b1 = std::min(n / 2 - 1, static_cast<int>(std::floor(fb + hw)));
            off_.push_back(static_cast<int>(idx_.size()));
            sz_.push_back(j);
            double sum = 0.0;
            const size_t first = wt_.size();
            for (int b = b0; b <= b1; ++b) {
                const double w = std::max(0.0, 1.0 - std::fabs(b - fb) / hw);
                idx_.push_back(b);
                wt_.push_back(static_cast<float>(w));
                sum += w;
            }
            if (sum <= 0.0) { idx_.push_back(std::clamp(static_cast<int>(std::lround(fb)), 1, n / 2 - 1)); wt_.push_back(1.0f); sum = 1.0; }
            for (size_t q = first; q < wt_.size(); ++q) wt_[q] = static_cast<float>(wt_[q] / sum);
            len_.push_back(static_cast<int>(idx_.size()) - off_.back());
            lf_.push_back(static_cast<float>(f));
        }
        nk_ = static_cast<int>(lf_.size());
        ldb_.assign(static_cast<size_t>(nk_), -200.0f);
    }

    // ------------------------------------------------------------------ analysis
    void windowFft(Size& s) {
        const int n = s.n;
        const int start = (wpos_ - n) & (kRing - 1);
        for (int i = 0; i < n; ++i)
            cbuf_[static_cast<size_t>(i)] = {ring_[static_cast<size_t>((start + i) & (kRing - 1))] * s.win[static_cast<size_t>(i)], 0.0f};
        s.fft.transform(cbuf_.data(), false);
        const int nb = n / 2 + 1;
        for (int b = 0; b < nb; ++b) {
            const std::complex<float>& z = cbuf_[static_cast<size_t>(b)];
            s.pw[static_cast<size_t>(b)] = z.real() * z.real() + z.imag() * z.imag();
        }
    }

    // parabolic interpolation on the log magnitude around bin b of a power spectrum
    void refine(const Size& s, int b, float& f, float& a) const {
        const float* pw = s.pw.data();
        const float tiny = 1e-24f;
        const float la = 0.5f * std::log(pw[b - 1] + tiny), lb = 0.5f * std::log(pw[b] + tiny), lc = 0.5f * std::log(pw[b + 1] + tiny);
        const float den = la - 2.0f * lb + lc;
        float d = 0.0f;
        if (den < -1e-9f) d = std::clamp(0.5f * (la - lc) / den, -0.5f, 0.5f);
        const float peak = lb - 0.25f * (la - lc) * d;
        f = (static_cast<float>(b) + d) * static_cast<float>(sr_) / static_cast<float>(s.n);
        a = std::exp(peak) * 2.0f / s.sumw;
    }

    void analyse(const Params& p) {
        peaks_.clear();
        if (mode_ == kFft) analyseFft(p); else analyseCqt(p);
        npeaks_ = static_cast<int>(peaks_.size());
        track(p);
    }

    void analyseFft(const Params& p) {
        Size& s = sizes_[0];
        windowFft(s);
        const int nb = s.n / 2;
        const float* pw = s.pw.data();
        const int lo = std::max(3, static_cast<int>(p.fmin * s.n / sr_));
        const int hi = std::min(nb - 3, static_cast<int>(p.fmax * s.n / sr_));
        float pmax = 0.0f;
        for (int b = lo; b <= hi; ++b) pmax = std::max(pmax, pw[b]);
        if (pmax < 1e-14f) return;
        const float floorp = pmax * std::pow(10.0f, -p.range_db * 0.1f);
        cand_.clear();
        for (int b = lo; b <= hi; ++b) {
            const float v = pw[b];
            if (v < floorp || v < pw[b - 1] || v <= pw[b + 1]) continue;
            if (!(v > 0.6f * (pw[b - 2] + pw[b + 2]))) continue;
            cand_.push_back({v, b});
        }
        std::sort(cand_.begin(), cand_.end(), [](const Cand& x, const Cand& y) { return x.p > y.p; });
        const int most = std::min(p.npart * 2, 256);
        acc_.clear();
        for (const Cand& c : cand_) {
            if (static_cast<int>(acc_.size()) >= most) break;
            bool masked = false;
            for (const Cand& a : acc_) {
                const float d = static_cast<float>(std::abs(c.b - a.b));
                if (d <= 50.0f && c.p < a.p / (1.0f + d * d * d * d)) { masked = true; break; }
            }
            if (masked) continue;
            acc_.push_back(c);
            Peak pk;
            refine(s, c.b, pk.f, pk.a);
            peaks_.push_back(pk);
        }
    }

    void analyseCqt(const Params& p) {
        for (auto& s : sizes_) windowFft(s);
        float dbmax = -200.0f;
        for (int k = 0; k < nk_; ++k) {
            const Size& s = sizes_[static_cast<size_t>(sz_[static_cast<size_t>(k)])];
            float acc = 0.0f;
            const int o = off_[static_cast<size_t>(k)], l = len_[static_cast<size_t>(k)];
            for (int q = 0; q < l; ++q) acc += wt_[static_cast<size_t>(o + q)] * s.pw[static_cast<size_t>(idx_[static_cast<size_t>(o + q)])];
            const float db = 10.0f * std::log10(acc + 1e-20f);
            ldb_[static_cast<size_t>(k)] = db;
            if (lf_[static_cast<size_t>(k)] >= p.fmin && lf_[static_cast<size_t>(k)] <= p.fmax) dbmax = std::max(dbmax, db);
        }
        if (dbmax < -130.0f) return;
        const float thr = dbmax - p.range_db;
        cand_.clear();
        for (int k = 1; k < nk_ - 1; ++k) {
            const float v = ldb_[static_cast<size_t>(k)];
            const float f = lf_[static_cast<size_t>(k)];
            if (v < thr || f < p.fmin || f > p.fmax) continue;
            if (v > ldb_[static_cast<size_t>(k - 1)] && v >= ldb_[static_cast<size_t>(k + 1)]) cand_.push_back({v, k});
        }
        std::sort(cand_.begin(), cand_.end(), [](const Cand& x, const Cand& y) { return x.p > y.p; });
        const int most = std::min(p.npart * 2, 256);
        acc_.clear();
        for (const Cand& c : cand_) {
            if (static_cast<int>(acc_.size()) >= most) break;
            bool masked = false;
            for (const Cand& a : acc_) {
                const float ds = static_cast<float>(std::abs(c.b - a.b)) / kBps;
                const float m = 2.0f * ds;
                if (ds <= 12.0f && c.p < a.p - 10.0f * std::log10(1.0f + m * m * m * m)) { masked = true; break; }
            }
            if (masked) continue;
            acc_.push_back(c);
            // frequency from the log axis (rough), then from the window of that bin (exact)
            const float la = ldb_[static_cast<size_t>(c.b - 1)], lb = ldb_[static_cast<size_t>(c.b)], lc = ldb_[static_cast<size_t>(c.b + 1)];
            const float den = la - 2.0f * lb + lc;
            float d = 0.0f;
            if (den < -1e-6f) d = std::clamp(0.5f * (la - lc) / den, -0.5f, 0.5f);
            const double midi = kMidiLo + (static_cast<double>(c.b) + d) / kBps;
            const double f0 = a4_ * std::pow(2.0, (midi - 69.0) / 12.0);
            const Size& s = sizes_[static_cast<size_t>(sz_[static_cast<size_t>(c.b)])];
            const int b0 = static_cast<int>(std::lround(f0 * s.n / sr_));
            int bm = std::clamp(b0, 2, s.n / 2 - 2);
            for (int q = std::max(2, bm - 1); q <= std::min(s.n / 2 - 2, bm + 1); ++q)
                if (s.pw[static_cast<size_t>(q)] > s.pw[static_cast<size_t>(bm)]) bm = q;
            Peak pk;
            if (s.pw[static_cast<size_t>(bm)] >= s.pw[static_cast<size_t>(bm - 1)] && s.pw[static_cast<size_t>(bm)] >= s.pw[static_cast<size_t>(bm + 1)]) {
                refine(s, bm, pk.f, pk.a);
            } else {
                pk.f = static_cast<float>(f0);
                pk.a = std::sqrt(std::max(s.pw[static_cast<size_t>(bm)], 0.0f)) * 2.0f / s.sumw;
            }
            peaks_.push_back(pk);
        }
    }

    // ------------------------------------------------------------------ tracks
    void track(const Params& p) {
        const int maxt = std::clamp(p.npart, 1, kMaxTracks);
        const float tol = std::max(5.0f, p.track_cents) / 1200.0f;
        for (auto& t : tr_) t.miss += t.alive ? 1 : 0;
        std::fill(taken_.begin(), taken_.end(), 0);
        // the strongest peaks first (they are sorted that way)
        int born = 0;
        for (const Peak& pk : peaks_) {
            int best = -1;
            float be = tol;
            for (int i = 0; i < kMaxTracks; ++i) {
                const Track& t = tr_[static_cast<size_t>(i)];
                if (!t.alive || taken_[static_cast<size_t>(i)]) continue;
                const float e = std::fabs(std::log2(pk.f / std::max(t.ft, 1.0f)));
                if (e < be) { be = e; best = i; }
            }
            if (best >= 0) {
                Track& t = tr_[static_cast<size_t>(best)];
                taken_[static_cast<size_t>(best)] = 1;
                t.ft = pk.f; t.at = pk.a; t.miss = 0; t.dying = false;
                continue;
            }
            // a new track in a free slot, within the limit of partials
            int nalive = 0, freeSlot = -1;
            for (int i = 0; i < kMaxTracks; ++i) {
                // a partial that is dying is still heard (and may be read by a late grain): its slot is not free
                if (tr_[static_cast<size_t>(i)].alive) { if (!tr_[static_cast<size_t>(i)].dying) ++nalive; }
                else if (freeSlot < 0) freeSlot = i;
            }
            if (freeSlot < 0 || nalive >= maxt) continue;
            Track& t = tr_[static_cast<size_t>(freeSlot)];
            t = Track();
            t.alive = true;
            if (++next_id_ == 0) ++next_id_;
            t.id = next_id_;
            t.f = t.ft = pk.f;
            t.a = 0.0f; t.at = pk.a;
            t.ph = static_cast<double>(rng_.uni()) * 2.0 * 3.14159265358979323846;
            t.on = true;
            t.tleft = 0.0f;                         // the scheduler picks the first grain
            t.fresh = true;
            taken_[static_cast<size_t>(freeSlot)] = 1;
            ++born;
        }
        for (int i = 0; i < kMaxTracks; ++i) {
            Track& t = tr_[static_cast<size_t>(i)];
            if (t.alive && !taken_[static_cast<size_t>(i)]) {
                t.at = 0.0f;
                if (!t.dying) { t.dying = true; t.die_hop = hh_ + 1; }
            }
        }
        (void)born;
        // the history: what every partial was at this analysis, for the grains that come late
        ++hh_;
        const size_t at = static_cast<size_t>(hh_ & static_cast<uint32_t>(hist_n_ - 1));
        for (int i = 0; i < kMaxTracks; ++i) {
            const Track& t = tr_[static_cast<size_t>(i)];
            const size_t k = static_cast<size_t>(i) * static_cast<size_t>(hist_n_) + at;
            hist_f_[k] = t.alive ? t.ft : 0.0f;
            hist_a_[k] = t.alive ? t.at : 0.0f;
            hist_id_[k] = t.alive ? t.id : 0;
        }
    }

    // ------------------------------------------------------------------ direction
    // a point uniform on the cap of angular radius S around the home
    void capPoint(float S, const Params& p, float& az, float& el) {
        const float cs = std::cos(S * amb::kDegToRad);
        const float c = cs + (1.0f - cs) * rng_.uni();
        const float s = std::sqrt(std::max(0.0f, 1.0f - c * c));
        const float ph = 2.0f * kPi * rng_.uni();
        const float lx = c, ly = s * std::cos(ph), lz = s * std::sin(ph);
        const float ce = std::cos(p.ele * amb::kDegToRad), se = std::sin(p.ele * amb::kDegToRad);
        const float x1 = lx * ce - lz * se, z1 = lx * se + lz * ce;
        const float ca = std::cos(p.azi * amb::kDegToRad), sa = std::sin(p.azi * amb::kDegToRad);
        const float X = x1 * ca - ly * sa, Y = x1 * sa + ly * ca;
        az = std::atan2(Y, X) * amb::kRadToDeg;
        el = std::asin(std::clamp(z1, -1.0f, 1.0f)) * amb::kRadToDeg;
    }

    void pickDirection(Track& t, const Params& p, float spread, float jdn, float jup) {
        float az = p.azi, el = p.ele;
        const float S = std::clamp(spread, 0.0f, 180.0f);
        if (p.scatter == kPitch) {
            const float oct = std::log2(std::max(t.f, 20.0f) / (p.a4 * 0.125f));    // 0 at A1
            const float pc = oct - std::floor(oct);                              // pitch class around A
            const float pos = (std::clamp(oct, 0.0f, 7.0f) / 7.0f) - 0.5f;       // -0.5 .. 0.5 over seven octaves
            az = p.azi + S * (2.0f * pc - 1.0f);
            el = std::clamp(p.ele + pos * S + 0.15f * S * rng_.bi(), -90.0f, 90.0f);
        } else if (p.scatter == kOrbit) {
            az = p.azi + S * rng_.bi();
            el = std::clamp(p.ele + 0.5f * S * rng_.bi(), -90.0f, 90.0f);
        } else if (S > 0.01f) {
            // uniform on the cap of angular radius S around the home
            const float cs = std::cos(S * amb::kDegToRad);
            const float c = cs + (1.0f - cs) * rng_.uni();
            const float s = std::sqrt(std::max(0.0f, 1.0f - c * c));
            const float ph = 2.0f * kPi * rng_.uni();
            const float lx = c, ly = s * std::cos(ph), lz = s * std::sin(ph);
            const float ce = std::cos(p.ele * amb::kDegToRad), se = std::sin(p.ele * amb::kDegToRad);
            const float x1 = lx * ce - lz * se, z1 = lx * se + lz * ce;
            const float ca = std::cos(p.azi * amb::kDegToRad), sa = std::sin(p.azi * amb::kDegToRad);
            const float X = x1 * ca - ly * sa, Y = x1 * sa + ly * ca;
            az = std::atan2(Y, X) * amb::kRadToDeg;
            el = std::asin(std::clamp(z1, -1.0f, 1.0f)) * amb::kRadToDeg;
        }
        t.pickAz = az;
        t.pickEl = el;
        t.pickRho = std::max(0.0f, p.rho - jdn + (jdn + jup) * rng_.uni());
        t.driftv = p.drift * (0.5f + rng_.uni()) * (rng_.uni() < 0.5f ? -1.0f : 1.0f);
        t.elapsed = 0.0f;
    }

    // ------------------------------------------------------------------ synthesis
    // grain envelope on u = 0..1: the peak sits at (1 - s) / 2, the sides are a hann blended with a cubic
    // (instant rise and long cubic decay at s = 1, the mirror at s = -1, a plain hann at 0)
    static float shapeEnv(float u, float s) {
        s = std::clamp(s, -1.0f, 1.0f);
        u = std::clamp(u, 0.0f, 1.0f);
        const float pk = std::clamp(0.5f * (1.0f - s), 0.004f, 0.996f);
        const float m = std::fabs(s);
        auto side = [](float x, float mix) {
            const float h = std::sin(0.5f * kPi * x);
            return (1.0f - mix) * h * h + mix * x * x * x;
        };
        if (u < pk) return side(u / pk, s < 0.0f ? m : 0.0f);
        return side((1.0f - u) / (1.0f - pk), s > 0.0f ? m : 0.0f);
    }

    void coefficients(const Track& t, const Params& p, float* c) const {
        float gW = 1.0f, gD = 1.0f;
        if (p.dist) amb::distanceGains(t.rho, true, p.rolloff_db, gW, gD);
        if (order_ < 0) {
            // lateral component: +y is the left; constant power between the two channels
            const float pan = 0.5f * (1.0f - std::clamp(t.vy, -1.0f, 1.0f));   // 0 = left, 1 = right
            const float l = std::cos(0.5f * kPi * pan), r = std::sin(0.5f * kPi * pan);
            if (p.dist) {
                // rho 1 is the full pan; inside it the image closes to the center; outside it fades like the bus
                const float k = std::sqrt(std::min(t.rho, 1.0f));
                const float g = t.rho > 1.0f ? gW * 1.41421356f : 1.0f;
                const float cen = std::sqrt(std::max(0.0f, 1.0f - k * k)) * amb::kInvSqrt2;
                c[0] = g * (cen + k * l);
                c[1] = g * (cen + k * r);
            } else {
                c[0] = l;
                c[1] = r;
            }
        } else {
            amb::evalSN3D(order_, t.vx, t.vy, t.vz, c);
            c[0] *= gW;
            for (int j = 1; j < nch_; ++j) c[j] *= gD;
        }
    }

    // the frequency and level a grain plays: the partial as it was `lag` analyses ago (nothing before it was born)
    void target(const Track& t, int slot, float& tf, float& ta) const {
        if (t.lag <= 0) { tf = t.ft; ta = t.at; return; }
        const size_t k = static_cast<size_t>(slot) * static_cast<size_t>(hist_n_) + static_cast<size_t>((hh_ - static_cast<uint32_t>(t.lag)) & static_cast<uint32_t>(hist_n_ - 1));
        if (hist_id_[k] == t.id && t.id != 0) { tf = hist_f_[k]; ta = hist_a_[k]; }
        else { tf = t.ft; ta = 0.0f; }
    }
    void pickLag(Track& t, const Params& p, float dd) {
        (void)p;
        if (maxdelay_ms_ <= 0.5f) { t.lag = 0; return; }
        const float maxs = maxdelay_ms_ * 0.001f * static_cast<float>(sr_);
        const float samples = maxs * dd * rng_.uni();
        t.lag = std::min(hist_n_ - 2, static_cast<int>(samples / static_cast<float>(std::max(1, hop_)) + 0.5f));
    }

    void synth(float* const* out, int nc, int n, const Params& p) {
        const float sr = static_cast<float>(sr_);
        const float d = std::clamp(p.disint, 0.0f, 1.0f);
        const float grain = std::max(10.0f, p.grain_ms) * 0.001f * sr;
        const float fade = std::max(1.0f, p.fade_ms * 0.001f * sr);
        const float tau = std::max(64.0f, 0.8f * static_cast<float>(hop_));
        const float ka = 1.0f - std::exp(-static_cast<float>(n) / tau);
        const float kg = 1.0f - std::exp(-static_cast<float>(n) / std::max(1.0f, p.glide_ms * 0.001f * sr));
        const float dt = static_cast<float>(n) / sr;
        // a grain that begins out of silence starts at `start` around the home (if set) and glides to its arrival
        auto snapStart = [&](Track& t, float dd) {
            if (p.start_deg < 0.0f) return;
            float az = p.azi, el = p.ele;
            const float S = std::clamp(p.start_deg, 0.0f, 180.0f) * dd;
            if (S > 0.01f) capPoint(S, p, az, el);
            t.vx = std::cos(el * amb::kDegToRad) * std::cos(az * amb::kDegToRad);
            t.vy = std::cos(el * amb::kDegToRad) * std::sin(az * amb::kDegToRad);
            t.vz = std::sin(el * amb::kDegToRad);
        };
        auto snap = [](Track& t) {
            t.vx = std::cos(t.pickEl * amb::kDegToRad) * std::cos(t.pickAz * amb::kDegToRad);
            t.vy = std::cos(t.pickEl * amb::kDegToRad) * std::sin(t.pickAz * amb::kDegToRad);
            t.vz = std::sin(t.pickEl * amb::kDegToRad);
            t.rho = t.pickRho;
        };
        const double w0 = 2.0 * 3.14159265358979323846 / sr_;
        alive_ = 0;
        active_ = 0;
        float cf[amb::kMaxChannels + 2];

        for (int ti = 0; ti < kMaxTracks; ++ti) {
            Track& t = tr_[static_cast<size_t>(ti)];
            float* gp = gprev_.data() + static_cast<size_t>(ti) * static_cast<size_t>(nch_);
            if (!t.alive) {
                t.shown = 0.0f;
                continue;
            }
            ++alive_;
            // spectral dispersion: the macro is tilted with the frequency of the partial
            float dd = d;
            if (p.tilt != 0.0f) {
                const float oct = std::clamp(std::log2(std::max(t.f, 20.0f) / 500.0f) / 3.0f, -1.0f, 1.0f);
                dd = std::clamp(d * (1.0f + std::clamp(p.tilt, -1.0f, 1.0f) * oct), 0.0f, 1.0f);
            }
            const float crumble = std::min(0.995f, std::clamp(p.crumble, 0.0f, 1.0f) * dd);
            const float spread = std::clamp(p.spread, 0.0f, 180.0f) * dd;
            const float jdn = std::max(0.0f, p.rho_dn) * dd, jup = std::max(0.0f, p.rho_up) * dd;
            const float fOld = t.f;
            float tf = t.ft, ta = t.at;
            target(t, ti, tf, ta);
            t.f += (tf - t.f) * ka;
            t.a += (ta - t.a) * ka;
            // a partial that is gone is kept while a delayed grain may still read its past
            // (only as far as the macro lets a grain reach back: at disint 0 nothing is kept)
            const float reach = maxdelay_ms_ * std::min(1.0f, d * (1.0f + std::fabs(std::clamp(p.tilt, -1.0f, 1.0f))));
            const bool waiting = reach > 0.5f && t.dying &&
                static_cast<float>(hh_ - t.die_hop) * static_cast<float>(hop_) <= reach * 0.001f * sr + 2.0f * static_cast<float>(hop_);
            if (t.at == 0.0f && t.a < 1e-6f && !waiting) {
                t.alive = false;
                std::fill(gp, gp + nch_, 0.0f);
                continue;
            }

            // grains (without crumble nothing stays silent)
            if (!t.on && crumble <= 0.01f) t.tleft = 0.0f;
            t.tleft -= static_cast<float>(n);
            int guard = 0;
            while (t.tleft <= 0.0f && guard++ < 8) {
                const float len = grain * (0.5f + rng_.uni());
                if (t.fresh) {
                    t.on = true;
                    t.tleft = t.glen = len;
                    pickDirection(t, p, spread, jdn, jup);
                    pickLag(t, p, dd);
                    t.fresh = false;
                    snap(t);
                    snapStart(t, dd);
                } else if (t.on && crumble > 0.01f) {
                    t.on = false;
                    t.tleft = std::min(20.0f * sr, len * crumble / (1.0f - crumble));
                } else {
                    const bool wasOff = !t.on;
                    t.on = true;
                    t.tleft = t.glen = len;
                    pickDirection(t, p, spread, jdn, jup);
                    pickLag(t, p, dd);
                    if (wasOff && t.env <= 0.0f) { snap(t); snapStart(t, dd); }
                }
            }
            if (t.tleft <= 0.0f) t.tleft = t.glen = grain;

            // direction: the pick (with its drift) is the target, the vector glides to it
            t.elapsed += dt;
            {
                const float az = (t.pickAz + t.driftv * t.elapsed) * amb::kDegToRad, el = t.pickEl * amb::kDegToRad;
                const float tx = std::cos(el) * std::cos(az), ty = std::cos(el) * std::sin(az), tz = std::sin(el);
                t.vx += (tx - t.vx) * kg;
                t.vy += (ty - t.vy) * kg;
                t.vz += (tz - t.vz) * kg;
                const float m = std::sqrt(t.vx * t.vx + t.vy * t.vy + t.vz * t.vz);
                if (m > 1e-6f) { t.vx /= m; t.vy /= m; t.vz /= m; } else { t.vx = 1.0f; t.vy = t.vz = 0.0f; }
            }
            t.rho += (t.pickRho - t.rho) * kg;
            const float envT = t.on ? 1.0f : 0.0f;
            const float step = static_cast<float>(n) / fade;
            t.env += std::clamp(envT - t.env, -step, step);
            // the shape of the grain shows more as the partial disintegrates
            // out of a grain (the silence of crumble) the envelope stays at the end of the last one: tleft then counts the silence
            const float u = t.on ? std::clamp(1.0f - t.tleft / std::max(1.0f, t.glen), 0.0f, 1.0f) : 1.0f;
            const float shaped = 1.0f - std::clamp(p.depth, 0.0f, 1.0f) * dd * (1.0f - shapeEnv(u, p.shape));
            t.shaped = shaped;
            // the fade of the gate has a flat start and end: a linear ramp has corners that tick
            const float ge = t.env * t.env * (3.0f - 2.0f * t.env);
            const float level = t.a * ge * shaped;
            t.shown = std::min(1.0f, level * 4.0f);
            if (t.env > 0.05f) ++active_;

            coefficients(t, p, cf);
            float gnew[amb::kMaxChannels + 2];
            bool any = false;
            for (int c = 0; c < nch_; ++c) {
                gnew[c] = cf[c] * level;
                if (std::fabs(gnew[c]) > 1e-8f || std::fabs(gp[c]) > 1e-8f) any = true;
            }
            // the oscillator keeps running even when silent, so a grain does not restart with the same phase
            const double f0 = fOld, f1 = t.f;
            double ph = t.ph;
            if (any) {
                for (int i = 0; i < n; ++i) {
                    const double f = f0 + (f1 - f0) * (static_cast<double>(i + 1) / n);
                    ph += w0 * f;
                    scratch_[static_cast<size_t>(i)] = static_cast<float>(std::sin(ph));
                }
                const float inv = 1.0f / static_cast<float>(n);
                for (int c = 0; c < nc; ++c) {
                    const float g0 = gp[c], g1 = gnew[c];
                    if (std::fabs(g0) < 1e-8f && std::fabs(g1) < 1e-8f) continue;
                    float* o = out[c];
                    const float dg = (g1 - g0) * inv;
                    float g = g0;
                    for (int i = 0; i < n; ++i) {
                        g += dg;
                        o[i] += scratch_[static_cast<size_t>(i)] * g;
                    }
                }
            } else {
                ph += w0 * 0.5 * (f0 + f1) * n;
            }
            ph = std::fmod(ph, 2.0 * 3.14159265358979323846);
            t.ph = ph;
            for (int c = 0; c < nch_; ++c) gp[c] = gnew[c];
        }
    }

    void dry(float* const* out, int nc, int n, const Params& p) {
        const float g = p.dry_db <= -100.0f ? 0.0f : std::pow(10.0f, p.dry_db * 0.05f);
        Track home;
        home.vx = std::cos(p.ele * amb::kDegToRad) * std::cos(p.azi * amb::kDegToRad);
        home.vy = std::cos(p.ele * amb::kDegToRad) * std::sin(p.azi * amb::kDegToRad);
        home.vz = std::sin(p.ele * amb::kDegToRad);
        home.rho = p.rho;
        float cf[amb::kMaxChannels + 2];
        coefficients(home, p, cf);
        const int lat = latency();
        const int base = wpos_ - n - lat;
        for (int c = 0; c < nc; ++c) {
            const float g1 = cf[c] * g, g0 = dryprev_[static_cast<size_t>(c)];
            dryprev_[static_cast<size_t>(c)] = g1;
            if (std::fabs(g0) < 1e-8f && std::fabs(g1) < 1e-8f) continue;
            const float dg = (g1 - g0) / static_cast<float>(n);
            float gg = g0;
            for (int i = 0; i < n; ++i) {
                gg += dg;
                out[c][i] += gg * ring_[static_cast<size_t>((base + i) & (kRing - 1))];
            }
        }
    }

    struct Cand {
        float p;
        int b;
    };

    double sr_ = 48000.0;
    float a4_ = 442.0f;
    int order_ = 3, nch_ = 16, mode_ = kFft, fft_ = 8192;
    int hop_ = 960, since_ = 0, filled_ = 0, wpos_ = 0, seed_ = 12345;
    int alive_ = 0, active_ = 0, npeaks_ = 0;
    std::vector<float> ring_, scratch_, gprev_, coef_, dryprev_;
    std::vector<Size> sizes_;
    std::vector<std::complex<float>> cbuf_;
    std::vector<Peak> peaks_;
    std::vector<Cand> cand_, acc_;
    std::vector<char> taken_;
    Track tr_[kMaxTracks];
    std::vector<float> hist_f_, hist_a_;
    std::vector<uint16_t> hist_id_;
    uint32_t hh_ = 0;
    int hist_n_ = 8;
    float maxdelay_ms_ = 0.0f;
    uint16_t next_id_ = 0;
    grain::Rng rng_;
    // log axis (CQT mode)
    int nk_ = 0;
    std::vector<int> off_, len_, sz_, idx_;
    std::vector<float> wt_, lf_, ldb_;
};

}  // namespace specscatter
}  // namespace gramsci

#endif
