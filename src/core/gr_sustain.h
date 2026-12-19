/**
 * @file gr_sustain.h
 * @brief Layered note sustainer core: freezes regions of a buffer and holds them with overlapping grains.
 *
 * No GUI, no Pd messages: the object (src/objects/sustain_tilde.cpp) owns the buffer (its own ring buffer, or a
 * named gr.buf~/Pd arrays), builds one Capture per layer on the Pd thread (the copy of the region, so the writer
 * may keep writing) and publishes it to the audio thread, which runs one Engine per layer.
 *
 * A layer is an independent sustain line: its own frozen material, grains, envelope, pitch, gain and -- in the
 * Ambisonics encode mode -- position and motion. Layers never share grain state.
 *
 * The bus rule (the plain multichannel object and the Ambisonics @mode bus): the grains of a layer share one
 * schedule (position, window, rate and gain), so every channel is the same source times a real coefficient and
 * the ratios between W, X, Y and Z (the direction) are kept. Nothing in a bus layer may differ per channel. In
 * the Ambisonics @mode encode the frozen material is mono/stereo and each grain is encoded on its own with
 * evalSourceCoeffs; that is where the per-layer movement lives.
 *
 * The pitch is a scalar ratio applied to every grain (resampling), evaluated inside the frozen region.
 */
#ifndef GR_SUSTAIN_H
#define GR_SUSTAIN_H

#include "m_pd.h"
#include "gr_grain.h"
#include "gr_pitch.h"
#include "gr_amb.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace gramsci {
namespace sustain {

constexpr int kMaxBufCh = grain::kMaxBufCh;
constexpr int kMaxAt = 8;
constexpr int kMaxLayers = 16;

// ------------------------------------------------------------------ envelope curves
enum Curve { kCurveLin = 0, kCurveExp, kCurveSCurve, kCurveCount };

inline const char* curveName(int c) {
    static const char* const names[kCurveCount] = {"linear", "exp", "scurve"};
    return c >= 0 && c < kCurveCount ? names[c] : "linear";
}
inline int curveFromName(const std::string& s) {
    for (int i = 0; i < kCurveCount; ++i)
        if (s == curveName(i)) return i;
    if (s == "lin" || s == "line") return kCurveLin;
    if (s == "exponential" || s == "log") return kCurveExp;
    if (s == "s" || s == "smooth" || s == "smoothstep") return kCurveSCurve;
    return -1;
}

// shaped progress of a ramp, t in [0, 1]; the same family going up (attack) and down (release)
inline float curveUp(int c, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    switch (c) {
        case kCurveExp: return (std::exp(3.0f * t) - 1.0f) / (std::exp(3.0f) - 1.0f);
        case kCurveSCurve: return t * t * (3.0f - 2.0f * t);
        default: return t;
    }
}
inline float curveDown(int c, float t) { return 1.0f - curveUp(c, t); }

// ------------------------------------------------------------------ motion of a layer (Ambisonics encode)
enum MotionParam { kMotionAzi = 0, kMotionRho, kMotionEl, kMotionParamCount };

inline const char* motionParamName(int p) {
    static const char* const names[kMotionParamCount] = {"azi", "rho", "el"};
    return p >= 0 && p < kMotionParamCount ? names[p] : "azi";
}
inline int motionParamFromName(const std::string& s) {
    if (s == "azi" || s == "az" || s == "azimuth") return kMotionAzi;
    if (s == "rho" || s == "dist" || s == "distance") return kMotionRho;
    if (s == "el" || s == "elev" || s == "elevation") return kMotionEl;
    return -1;
}
inline void defaultMotionRange(int param, float& out_min, float& out_max) {
    switch (param) {
        case kMotionRho:
            out_min = 0.2f;
            out_max = 2.0f;
            return;
        case kMotionEl:
            out_min = -89.0f;
            out_max = 89.0f;
            return;
        default:
            out_min = -180.0f;
            out_max = 180.0f;
            return;
    }
}

enum Motion {
    kMotionOff = 0,
    kMotionRandom,
    kMotionCw,
    kMotionCcw,
    kMotionLissajous,
    kMotionCount,
    // backward-compatible aliases
    kMotionRotate = kMotionCcw,
    kMotionLfo = kMotionLissajous,
    kMotionDrift = kMotionRandom
};

inline const char* motionName(int m) {
    static const char* const names[kMotionCount] = {"off", "random", "cw", "ccw", "lissajous"};
    return m >= 0 && m < kMotionCount ? names[m] : "off";
}
inline int motionFromName(const std::string& s) {
    for (int i = 0; i < kMotionCount; ++i)
        if (s == motionName(i)) return i;
    if (s == "rotate") return kMotionCcw;
    if (s == "lfo") return kMotionLissajous;
    if (s == "drift") return kMotionRandom;
    return -1;
}

inline float wrap180(float a) {
    if (!std::isfinite(a)) return 0.0f;
    a = std::fmod(a + 180.0f, 360.0f);
    if (a < 0.0f) a += 360.0f;
    return a - 180.0f;
}

// ------------------------------------------------------------------ parameters: one per layer
struct EnvNorm {
    float mean_amp[grain::kEnvCount] = {};
    float mean_sq[grain::kEnvCount] = {};
    EnvNorm() {
        const auto& E = grain::envTables();
        for (int e = 0; e < grain::kEnvCount; ++e) {
            double sa = 0.0, ss = 0.0;
            for (int i = 0; i < grain::kEnvSize; ++i) {
                const double v = E.t[e][i];
                sa += v;
                ss += v * v;
            }
            mean_amp[e] = static_cast<float>(sa / static_cast<double>(grain::kEnvSize));
            mean_sq[e] = static_cast<float>(ss / static_cast<double>(grain::kEnvSize));
        }
    }
};

inline const EnvNorm& envNorm() {
    static const EnvNorm en;
    return en;
}

struct Params {
    float grain_ms = 100.0f;       // grain duration and frozen window length (grdur / len)
    float grmax_ms = 4000.0f;      // ceiling for grain_ms
    float len_ms = 100.0f;         // kept equal to grain_ms (unified grdur/len)
    float at_ms[kMaxAt] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}; // ms into the past from write head (0 = write head)
    int npoints = 1;               // how many entries of at_ms are used
    bool pick_rand = false;        // false (seq): join all at_ms regions in order; true (rand): pick one at random
    float jit_ms = 10.0f;          // position jitter, in milliseconds
    float scan = 0.0f;             // read head speed inside the frozen region (0 frozen, 1 natural)
    float pitch_st = 0.0f;         // shifter, semitones
    float glide_ms = 25.0f;
    float attack_ms = 20.0f;
    float release_ms = 50.0f;      // fade of the note-off
    float hold_ms = 0.0f;          // 0 = until release
    float stopfade_ms = 5.0f;      // fade of the stop message
    float retrig_ms = 100.0f;      // release + delay time when retriggering a sounding layer
    int curve = kCurveLin;         // attack/release curve
    bool legato = false;           // a trig on a sounding layer only swaps the material (no new attack)
    float gain_db = 0.0f;
    float mix = 1.0f;              // wet only (the object has no dry input)
    int voices = 4;                // overlapping grains of the layer in pairs (2, 4, 6...; hop = grain / voices)
    bool pitchsync = false;        // grains locked to the period of the frozen sound
    int env = grain::Hann;
    int interp = 2;
    bool sr_comp = true;
    bool mute = false;
    bool solo = false;
    // Ambisonics encode mode (gr.spat.amb.enc.sustain~ @mode encode)
    float az = 0.0f, el = 0.0f, dist = 1.0f, spread = 0.2f;
    int motion = kMotionOff;
    int motion_param = kMotionAzi;
    float speed = 0.1f;            // Hz: rotation/lissajous frequency, or point-change rate (ramp = 1/freq)
    float motion_min = -180.0f;    // lower bound of motion parameter range
    float motion_max = 180.0f;     // upper bound of motion parameter range
    float motion_ratio = 1.5f;     // Lissajous frequency ratio (f2 / f1)
    float range = 360.0f;          // walk/LFO swing, in degrees (legacy)
    float center = 0.0f;           // center azimuth (legacy)
    float phase = 0.0f;            // LFO/lissajous phase, 0..1
};

// shared by the layers of one object
struct Globals {
    float minf0 = 55.0f;
    float maxf0 = 1200.0f;
    int seed = 12345;
};

struct Capture {
    long base = 0;                 // write head in the source buffer at trigger time
    long valid_frames = 0;         // valid recorded frames at trigger time
    float at_ms[kMaxAt] = {};      // chosen regions (ms into the past from base)
    int nch = 0;
    float sr = 0.0f;               // sample rate of the buffer
    float f0 = 0.0f;               // detected pitch of the frozen region (0 = unvoiced)
    float period = 0.0f;           // its period, in frames of the buffer
    bool voiced = false;
    int points = 0;                // regions that went in
};

inline int wrapIndex(long i, int n) {
    if (n <= 0) return 0;
    long m = i % n;
    if (m < 0) m += n;
    return static_cast<int>(m);
}

/**
 * Records the frozen window coordinates in `cap` on the Pd thread without copying samples.
 * `base` is the frame the ruler is at now (the write head of a ring buffer, or the end of a plain array).
 */
inline bool buildCapture(const grain::BufferView& bv, const Params& p, const Globals& g, long base, Capture& cap,
                         long max_valid_frames = -1) {
    cap = Capture();
    if (bv.nch <= 0 || bv.frames < 16) return false;
    const float bsr = bv.sr > 0.0f ? bv.sr : 48000.0f;
    cap.sr = bsr;
    cap.nch = std::min(bv.nch, kMaxBufCh);
    cap.base = base;
    cap.valid_frames = max_valid_frames > 0 ? std::min<long>(bv.frames, max_valid_frames) : static_cast<long>(bv.frames);

    // which regions: all of them in order, or one at random
    int first = 0, count = std::clamp(p.npoints, 1, kMaxAt);
    if (p.pick_rand && count > 1) {
        grain::Rng r;
        r.seed(static_cast<uint32_t>(g.seed) * 2654435761u);
        first = std::min(count - 1, static_cast<int>(r.uni() * static_cast<float>(count)));
        count = 1;
    }
    cap.points = count;
    for (int k = 0; k < count; ++k)
        cap.at_ms[k] = p.at_ms[std::clamp(first + k, 0, kMaxAt - 1)];

    if (p.pitchsync) {
        long len = static_cast<long>(std::lround(0.001 * static_cast<double>(std::max(20.0f, p.grain_ms)) * bsr));
        len = std::clamp<long>(len, std::min<long>(64, cap.valid_frames), std::max<long>(64, cap.valid_frames));
        const long end0 = base - static_cast<long>(std::lround(0.001 * static_cast<double>(cap.at_ms[0]) * bsr));
        const long start0 = end0 - len;
        const long analyze = std::min(len, static_cast<long>(0.15 * bsr));
        const long from = len / 2 - analyze / 2;
        pitch::YinTracker trk;
        trk.prepare(bsr, std::max(30.0f, g.minf0), std::min(2000.0f, std::max(g.minf0 + 20.0f, g.maxf0)));
        for (long i = 0; i < analyze; ++i)
            trk.push(bv.vec[0][wrapIndex(start0 + from + i, bv.frames)].w_float, 0.15f, -55.0f);
        if (trk.voiced()) {
            cap.voiced = true;
            cap.period = trk.period();
            cap.f0 = cap.period > 0.0f ? static_cast<float>(bsr) / cap.period : 0.0f;
        }
    }
    return true;
}

// ----------------------------------------------------------------------------------------------- the audio engine
// One Engine per layer. render() always writes its own output buffers (overwrites), so the object renders each
// layer into a scratch and mixes the layers itself (mute/solo).
class Engine {
public:
    enum Req { kNone = 0, kRestart = 1, kRelease = 2, kStop = 3, kRetrigRelease = 4 };
    // states reported at the outlet
    enum { kIdle = 0, kPlaying = 1, kReleasing = 2 };

    // Ambisonics encode: the frozen material is mono/stereo and every grain is encoded on its own
    struct Spatial {
        int mode = 0;            // 0 bus (never encodes), 1 encode, 2 auto (encode when the capture has <= 2 ch)
        int order = 3;
        bool external_spat = false;
    };

    struct GrainViz {
        bool on = false;
        float azi = 0.0f, el = 0.0f, rho = 1.0f, ph = 0.0f;
        float db = 0.0f, st = 0.0f, dur = 100.0f, pos = 0.0f;
    };
    static constexpr int kMaxLayerViz = 32;

    void init(double sr, int emit_channels) {
        sr_ = sr;
        emit_ = std::max(1, emit_channels);
        // grains per emission times the largest overlap the pitch lock may ask for
        const int want_most = std::max(68, 18 * emit_);
        if (pool_.capacity() == 0 || most_ != want_most) {
            most_ = want_most;
            pool_.init(most_);
            pool_.loop = true;
            pool_.steal = false;
            reset();
        }
    }

    // Pd thread: the audio thread takes the request at the next block
    void restartRequest() { req_.store(kRestart, std::memory_order_release); }
    void releaseRequest() { req_.store(kRelease, std::memory_order_release); }
    void stopRequest() { req_.store(kStop, std::memory_order_release); }
    void retrigReleaseRequest(float ms) {
        retrig_fade_ms_.store(std::max(0.5f, ms), std::memory_order_relaxed);
        req_.store(kRetrigRelease, std::memory_order_release);
    }

    // audio thread: returns true if audio was written to `out`, false if layer is idle/silent
    bool render(float* const* out, int nout, int n, const grain::BufferView* src_bv, const Capture* cap,
                const Params& p, double sr, const Spatial* sp) {
        sr_ = sr;
        const int req = req_.exchange(kNone, std::memory_order_acquire);
        if (state_ == kIdle && req != kRestart) {
            if (viz_dirty_) {
                for (int k = 0; k < kMaxLayerViz; ++k) viz_[static_cast<size_t>(k)].on = false;
                viz_dirty_ = false;
            }
            return false;
        }
        const bool restarted = (req == kRestart);
        if (restarted) {
            if (state_ == kIdle) {
                ratio_ = std::exp2(static_cast<double>(p.pitch_st) / 12.0);
                cur_az_ = p.az;
                cur_el_ = p.el;
                cur_dist_ = p.dist;
                walk_left_ = 0.0;
            }
            if (!(p.legato && state_ != kIdle)) pool_.clear();
            pos_ = 0.0;
            next_ = 0.0;
            state_ = kPlaying;
            stopping_ = false;
            hold_left_ = p.hold_ms > 0.0f ? static_cast<int>(0.001 * static_cast<double>(p.hold_ms) * sr) : 0;
            // a trig during the release starts the new attack from the current amplitude: no click
            if (p.legato && amp_ >= 1.0) env_active_ = false;
            else startRamp(1.0f, p.attack_ms, p.curve);
        } else if (req == kRelease) {
            if (state_ == kPlaying) {
                state_ = kReleasing;
                startRamp(0.0f, p.release_ms, p.curve);
            }
        } else if (req == kStop) {
            if (state_ != kIdle) {
                state_ = kReleasing;
                stopping_ = true;
                startRamp(0.0f, std::max(0.5f, p.stopfade_ms), kCurveLin);
            }
        } else if (req == kRetrigRelease) {
            if (state_ != kIdle) {
                state_ = kReleasing;
                stopping_ = true;
                startRamp(0.0f, retrig_fade_ms_.load(std::memory_order_relaxed), p.curve);
            }
        }

        // shifter: one ratio for every channel, smoothed
        const double want = std::exp2(static_cast<double>(p.pitch_st) / 12.0);
        const double a = p.glide_ms > 0.0f
                             ? std::exp(-static_cast<double>(n) / (0.001 * static_cast<double>(p.glide_ms) * sr))
                             : 0.0;
        ratio_ = a * ratio_ + (1.0 - a) * want;
        if (std::fabs(ratio_ - want) < 1e-5) ratio_ = want;

        const bool have = src_bv && src_bv->nch > 0 && src_bv->frames >= 16 && cap && cap->points > 0;
        if (!have) {
            state_ = kIdle;
            amp_ = 0.0;
            env_active_ = false;
            return false;
        }

        // encode mode: decided block by block, so a buffer that appears later is picked up
        const bool encode = sp && (sp->mode == 1 || (sp->mode == 2 && src_bv->nch <= 2));
        const int order = sp ? std::clamp(sp->order, 0, amb::kMaxOrder) : 0;

        grain::BufferView bv = *src_bv;
        bv.nch = encode ? std::min(src_bv->nch, 2) : std::min(src_bv->nch, nout);
        if (bv.nch <= 0) return false;

        const double bsr = bv.sr > 0.0f ? static_cast<double>(bv.sr) : sr;
        const double inc = ratio_ * (p.sr_comp ? (bsr / sr) : 1.0);

        // grain and hop of this block: grain size is bounded by the source buffer length
        double grain = 0.001 * static_cast<double>(std::max(20.0f, p.grain_ms)) * sr;
        const double gmax = static_cast<double>(bv.frames) / std::max(0.05, inc);
        grain = std::clamp(grain, 8.0, std::max(8.0, gmax));
        // overlapping grains in pairs (multiples of 2: 2, 4, 6, ...), bounded by pool capacity
        int voices = std::clamp((p.voices + 1) & ~1, 2, 16);
        const int max_overlap = std::max(2, (most_ / std::max(1, bv.nch) - 2) & ~1);
        voices = std::min(voices, max_overlap);
        double hop = grain / static_cast<double>(voices);
        if (p.pitchsync && cap->voiced && cap->period > 1.0f) {
            const double per = static_cast<double>(cap->period) / std::max(0.05, inc);   // one period, in output samples
            const int mult = std::max(1, static_cast<int>(std::lround(hop / std::max(2.0, per))));
            const double snapped_hop = static_cast<double>(mult) * per;
            const double snapped_grain = snapped_hop * static_cast<double>(voices);
            if (snapped_grain >= 8.0 && snapped_grain <= gmax) {
                hop = snapped_hop;
                grain = snapped_grain;
            }
        }
        hop = std::clamp(hop, 1.0, grain);

        const int env_id = std::clamp(p.env, 0, grain::kEnvCount - 1);
        const auto& en = envNorm();
        const double overlap = grain / hop;
        const bool coherent = p.pitchsync && cap->voiced && p.jit_ms <= 0.0f && p.scan == 0.0f;
        const float norm =
            coherent
                ? static_cast<float>(std::min(2.0, 1.0 / std::max(0.05, overlap * static_cast<double>(en.mean_amp[env_id]))))
                : static_cast<float>(std::min(2.0, 1.0 / std::sqrt(std::max(0.05, overlap * static_cast<double>(en.mean_sq[env_id])))));
        const float level =
            norm * std::exp2(static_cast<float>(p.gain_db) / 6.020599913f) * std::clamp(p.mix, 0.0f, 1.0f);

        const int grain_frames = std::max(8, static_cast<int>(std::lround(grain)));
        const double grain_cap_frames = static_cast<double>(grain_frames) * inc;
        if (restarted || (p.scan == 0.0f && last_grain_ > 0 && grain_frames != last_grain_)) {
            pos_ = 0.0;
        }
        if (!restarted && last_grain_ > 0 && grain_frames != last_grain_) pool_.rescaleActive(grain_frames);
        last_grain_ = grain_frames;
        last_hop_ = hop;
        pool_.limit = std::min(most_, (voices + 2) * bv.nch);
        pool_.interp = std::clamp(p.interp, 0, 2);

        for (int c = 0; c < nout; ++c) std::fill(out[c], out[c] + n, 0.0f);

        if (encode) {
            if (state_ != kIdle) {
                advanceMotion(p, static_cast<double>(n) / sr_, sp && sp->external_spat);
            } else if ((sp && sp->external_spat) || p.motion == kMotionOff) {
                cur_az_ = p.az;
                cur_el_ = p.el;
                cur_dist_ = p.dist;
            }
        }

        if (state_ != kIdle) {
            if (next_ > hop) next_ = hop;
            while (next_ < static_cast<double>(n)) {
                const int at = std::max(0, static_cast<int>(std::lround(next_)));
                if (encode)
                    emitEncode(at, grain_frames, grain_cap_frames, inc, hop, p, bv, *cap, order,
                               sp && sp->external_spat);
                else
                    emit(at, grain_frames, grain_cap_frames, inc, hop, p, bv, *cap);
                next_ += hop;
            }
            next_ -= static_cast<double>(n);
        }

        pool_.render(out, nout, n, bv, level);
        applyEnvelope(out, nout, n, p);

        if (p.hold_ms > 0.0f && state_ == kPlaying) {
            hold_left_ -= n;
            if (hold_left_ <= 0) {
                state_ = kReleasing;
                startRamp(0.0f, p.release_ms, p.curve);
            }
        }
        if (state_ == kReleasing && amp_ <= 0.0f && !env_active_) {
            state_ = kIdle;
            stopping_ = false;
            pool_.stopAll();
        }

        // snapshot active grains for scene particle visualization
        if (encode && state_ != kIdle) {
            int k = 0;
            const float layer_db = p.gain_db + (amp_ > 1e-4 ? 20.0f * std::log10(static_cast<float>(amp_)) : -80.0f);
            for (int i = 0; i < pool_.capacity() && k < kMaxLayerViz; ++i) {
                const grain::Grain& g = pool_.at(i);
                if (!g.on || g.len <= 0) continue;
                viz_[static_cast<size_t>(k++)] = {
                    true, g.azi, g.el, g.rho,
                    std::clamp(static_cast<float>(g.age) / static_cast<float>(g.len), 0.0f, 1.0f),
                    layer_db, p.pitch_st, p.grain_ms, static_cast<float>(g.start_norm)
                };
            }
            for (; k < kMaxLayerViz; ++k) viz_[static_cast<size_t>(k)].on = false;
            viz_dirty_ = true;
        } else if (viz_dirty_) {
            for (int k = 0; k < kMaxLayerViz; ++k) viz_[static_cast<size_t>(k)].on = false;
            viz_dirty_ = false;
        }
        return true;
    }

    int copyParticles(GrainViz* dst, int max_n) const {
        int n = 0;
        for (int k = 0; k < kMaxLayerViz && n < max_n; ++k) {
            const GrainViz& v = viz_[static_cast<size_t>(k)];
            if (v.on) dst[n++] = v;
        }
        return n;
    }

    int state() const { return state_; }
    double ratio() const { return ratio_; }
    int lastGrain() const { return last_grain_; }
    double lastHop() const { return last_hop_; }
    int activeGrains() const { return pool_.count(); }
    float position() const { return static_cast<float>(pos_); }
    float amp() const { return static_cast<float>(amp_); }
    float az() const { return cur_az_; }
    float el() const { return cur_el_; }
    float dist() const { return cur_dist_; }
    void setSeed(int s) {
        seed_ = s;
        rng_.seed(static_cast<uint32_t>(std::max(1, seed_)) * 2654435761u);
    }

    void reset() {
        pool_.clear();
        pos_ = 0.0;
        next_ = 0.0;
        amp_ = 0.0;
        ratio_ = 1.0;
        hold_left_ = 0;
        state_ = kIdle;
        stopping_ = false;
        env_active_ = false;
        motion_t_ = 0.0;
        walk_left_ = 0.0;
        walk_len_ = 1.0;
        walk_from_ = 0.0f;
        walk_to_ = 0.0f;
        walk_param_ = -1;
        last_motion_ = kMotionOff;
        cur_az_ = 0.0f;
        cur_el_ = 0.0f;
        cur_dist_ = 1.0f;
        rng_.seed(static_cast<uint32_t>(std::max(1, seed_)) * 2654435761u);
        req_.store(kNone, std::memory_order_release);
    }

private:
    int most_ = grain::kMaxVoices;
    int emit_ = 2;

    double nextGrainStart(double hop, double inc, double grain_cap_frames, const Params& p,
                          const grain::BufferView& bv, const Capture& cap) {
        const double cap_len = static_cast<double>(bv.frames);
        const double cap_sr = bv.sr > 0.0f ? static_cast<double>(bv.sr) : sr_;
        const double jit_frames = std::max(0.0, 0.001 * static_cast<double>(p.jit_ms) * cap_sr);
        const double win_len = std::clamp(grain_cap_frames, 16.0, cap_len);
        const int npts = std::max(1, cap.points);
        const double total_span = static_cast<double>(npts) * win_len;

        double p_off = pos_;
        if (jit_frames > 0.0) {
            p_off += (p.scan == 0.0f) ? jit_frames * static_cast<double>(rng_.uni())
                                      : 0.5 * jit_frames * static_cast<double>(rng_.bi());
        }
        p_off = std::fmod(p_off, total_span);
        if (p_off < 0.0) p_off += total_span;

        const int pt_idx = std::clamp(static_cast<int>(p_off / win_len), 0, npts - 1);
        const double in_pt = p_off - static_cast<double>(pt_idx) * win_len;
        const double end = static_cast<double>(cap.base) - 0.001 * static_cast<double>(cap.at_ms[pt_idx]) * cap_sr;
        double start = end - win_len + in_pt;
        start = std::fmod(start, cap_len);
        if (start < 0.0) start += cap_len;

        pos_ += hop * std::max(0.1, inc) * static_cast<double>(p.scan);
        pos_ = std::fmod(pos_, total_span);
        if (pos_ < 0.0) pos_ += total_span;
        return start;
    }

    // one grain per channel, all of them with the same position, window and rate (the bus rule)
    void emit(int at, int grain_frames, double grain_cap_frames, double inc, double hop, const Params& p,
              const grain::BufferView& bv, const Capture& cap) {
        if (bv.frames < 16) return;
        const double start = nextGrainStart(hop, inc, grain_cap_frames, p, bv, cap);

        for (int c = 0; c < bv.nch; ++c) {
            grain::Grain* g = pool_.alloc();
            if (!g) break;
            g->len = grain_frames;
            g->pos = start;
            g->inc = inc;
            g->env = std::clamp(p.env, 0, grain::kEnvCount - 1);
            g->env_pos = 0.0f;
            g->env_inc = static_cast<float>(grain::kEnvSize) / static_cast<float>(grain_frames);
            g->env_rev = false;
            g->chan = c;
            g->delay = at;
            g->gain = 1.0f;
            g->nz = 1;
            g->idx[0] = static_cast<uint8_t>(c);
            g->coef[0] = 1.0f;
            g->start_norm = start / std::max(1, bv.frames);
            g->span_norm = static_cast<double>(grain_frames) / std::max(1, bv.frames);
        }
    }

    // Ambisonics encode: one grain per source channel (1 or 2), each with its own direction coefficients
    void emitEncode(int at, int grain_frames, double grain_cap_frames, double inc, double hop, const Params& p,
                    const grain::BufferView& bv, const Capture& cap, int order, bool /*external_spat*/ = false) {
        if (bv.frames < 16) return;
        const double start = nextGrainStart(hop, inc, grain_cap_frames, p, bv, cap);

        const int nout = amb::channelsForOrder(order);
        const int srcs = std::min(bv.nch, 2);
        const float spread = std::clamp(p.spread, 0.0f, 1.0f);
        for (int s = 0; s < srcs; ++s) {
            float az = cur_az_;
            if (srcs == 2) az += (s == 0 ? -15.0f : 15.0f);      // a stereo pair, 30 degrees apart
            az += spread * 90.0f * static_cast<float>(rng_.bi());
            const float el = std::clamp(cur_el_ + spread * 25.0f * static_cast<float>(rng_.bi()), -89.0f, 89.0f);
            const float dist = std::max(0.0f, cur_dist_);
            float coefs[amb::kMaxChannels];
            amb::evalSourceCoeffs(order, amb::Norm::SN3D, true, 6.0f, 1.0f, az, el, dist, coefs);
            grain::Grain* g = pool_.alloc();
            if (!g) break;
            g->len = grain_frames;
            g->pos = start;
            g->inc = inc;
            g->env = std::clamp(p.env, 0, grain::kEnvCount - 1);
            g->env_pos = 0.0f;
            g->env_inc = static_cast<float>(grain::kEnvSize) / static_cast<float>(grain_frames);
            g->env_rev = false;
            g->chan = s;
            g->delay = at;
            g->gain = 1.0f;
            g->azi = az;
            g->el = el;
            g->rho = dist;
            g->spread = spread;
            grain::denseCoefs(*g, coefs, nullptr, nout, nout);
            g->start_norm = start / std::max(1, bv.frames);
            g->span_norm = static_cast<double>(grain_frames) / std::max(1, bv.frames);
        }
    }

    // motion of the layer, advanced hop by hop (encode mode); the clock survives a retrigger
    void advanceMotion(const Params& p, double dt, bool external_spat = false) {
        motion_t_ += dt;
        if (external_spat || p.motion == kMotionOff) {
            cur_az_ = p.az;
            cur_el_ = p.el;
            cur_dist_ = p.dist;
            last_motion_ = p.motion;
            walk_param_ = -1;
            walk_left_ = 0.0;
            return;
        }
        if (p.motion != last_motion_ || p.motion_param != walk_param_) {
            cur_az_ = p.az;
            cur_el_ = p.el;
            cur_dist_ = p.dist;
            walk_left_ = 0.0;
            last_motion_ = p.motion;
            walk_param_ = p.motion_param;
        }

        // Keep non-animated parameters locked to user values
        if (p.motion_param != kMotionAzi) cur_az_ = p.az;
        if (p.motion_param != kMotionEl) cur_el_ = p.el;
        if (p.motion_param != kMotionRho) cur_dist_ = p.dist;

        float lo = std::min(p.motion_min, p.motion_max);
        float hi = std::max(p.motion_min, p.motion_max);
        if (p.motion_param == kMotionEl) {
            lo = std::clamp(lo, -89.0f, 89.0f);
            hi = std::clamp(hi, -89.0f, 89.0f);
        } else if (p.motion_param == kMotionRho) {
            lo = std::clamp(lo, 0.0f, 100.0f);
            hi = std::clamp(hi, 0.0f, 100.0f);
        }

        const double freq = std::max(0.001, static_cast<double>(p.speed));
        switch (p.motion) {
            case kMotionRandom: {
                const double interval = 1.0 / freq;
                walk_left_ -= dt;
                if (walk_left_ <= 0.0) {
                    walk_from_ = (p.motion_param == kMotionRho)
                                     ? cur_dist_
                                     : (p.motion_param == kMotionEl ? cur_el_ : wrap180(cur_az_));
                    const float target = lo + (hi - lo) * static_cast<float>(rng_.uni());
                    walk_to_ = (p.motion_param == kMotionAzi) ? wrap180(target) : target;
                    walk_left_ = interval;
                    walk_len_ = interval;
                }
                const double u = std::clamp(1.0 - walk_left_ / std::max(1e-6, walk_len_), 0.0, 1.0);
                if (p.motion_param == kMotionAzi) {
                    // Shortest path around the circle with wrap-around at +/-180
                    const float delta = wrap180(walk_to_ - walk_from_);
                    cur_az_ = wrap180(walk_from_ + static_cast<float>(u) * delta);
                } else if (p.motion_param == kMotionRho) {
                    cur_dist_ = std::clamp(walk_from_ + static_cast<float>(u) * (walk_to_ - walk_from_), 0.0f, 100.0f);
                } else {
                    cur_el_ = std::clamp(walk_from_ + static_cast<float>(u) * (walk_to_ - walk_from_), -89.0f, 89.0f);
                }
                return;
            }
            case kMotionCw:
            case kMotionCcw: {
                const bool ccw = (p.motion == kMotionCcw);
                if (p.motion_param == kMotionAzi && (hi - lo) >= 359.9f) {
                    const float dir = ccw ? 1.0f : -1.0f;
                    cur_az_ = wrap180(p.az + dir * 360.0f * static_cast<float>(freq * motion_t_));
                    return;
                }
                // Linear ramp ping-pong between lo and hi, each leg lasting 1/freq seconds
                const double u = std::fmod(motion_t_ * freq, 2.0);
                const double tri = ccw ? (u < 1.0 ? u : 2.0 - u) : (u < 1.0 ? 1.0 - u : u - 1.0);
                const float val = lo + static_cast<float>(tri) * (hi - lo);
                if (p.motion_param == kMotionAzi) cur_az_ = wrap180(val);
                else if (p.motion_param == kMotionRho) cur_dist_ = std::clamp(val, 0.0f, 100.0f);
                else cur_el_ = std::clamp(val, -89.0f, 89.0f);
                return;
            }
            case kMotionLissajous: {
                const double two_pi = 2.0 * 3.14159265358979323846;
                const double ratio = std::max(0.01, static_cast<double>(p.motion_ratio));
                const double ph1 = two_pi * (freq * motion_t_);
                const double ph2 = two_pi * (freq * ratio * motion_t_ + static_cast<double>(p.phase));
                const float center = 0.5f * (lo + hi);
                const float half = 0.5f * (hi - lo);
                const float val = center + half * 0.5f * static_cast<float>(std::sin(ph1) + std::sin(ph2));
                if (p.motion_param == kMotionAzi) cur_az_ = wrap180(val);
                else if (p.motion_param == kMotionRho) cur_dist_ = std::clamp(val, 0.0f, 100.0f);
                else cur_el_ = std::clamp(val, -89.0f, 89.0f);
                return;
            }
            default:
                cur_az_ = p.az;
                cur_el_ = p.el;
                cur_dist_ = p.dist;
                return;
        }
    }

    void startRamp(float to, float ms, int curve) {
        env_from_ = static_cast<float>(amp_);
        env_to_ = to;
        env_curve_ = curve;
        env_len_ = std::max(1.0, 0.001 * static_cast<double>(std::max(0.0f, ms)) * sr_);
        env_pos_ = 0.0;
        env_active_ = true;
    }

    void applyEnvelope(float* const* out, int nout, int n, const Params& p) {
        (void)p;
        if (!env_active_) {
            if (amp_ < 1.0) {
                const float a = static_cast<float>(amp_);
                for (int c = 0; c < nout; ++c)
                    for (int i = 0; i < n; ++i) out[c][i] *= a;
            }
            return;
        }
        for (int i = 0; i < n; ++i) {
            const float t = static_cast<float>(std::min(1.0, env_pos_ / env_len_));
            const float shaped = env_to_ >= env_from_ ? curveUp(env_curve_, t) : curveDown(env_curve_, 1.0f - t);
            amp_ = static_cast<double>(env_from_) + static_cast<double>(env_to_ - env_from_) * shaped;
            if (++env_pos_ >= env_len_) {
                amp_ = env_to_;
                env_active_ = false;
            }
            const float a = static_cast<float>(amp_);
            if (a < 1.0f)
                for (int c = 0; c < nout; ++c) out[c][i] *= a;
        }
    }

    grain::Pool pool_;
    grain::Rng rng_;
    double sr_ = 48000.0;
    double pos_ = 0.0;
    double next_ = 0.0;
    double ratio_ = 1.0;
    double amp_ = 0.0;
    int hold_left_ = 0;
    int last_grain_ = 0;
    double last_hop_ = 0.0;
    int state_ = kIdle;
    bool stopping_ = false;
    int seed_ = 12345;
    // envelope ramp
    double env_pos_ = 0.0, env_len_ = 1.0;
    float env_from_ = 0.0f, env_to_ = 0.0f;
    int env_curve_ = kCurveLin;
    bool env_active_ = false;
    // motion (encode mode)
    double motion_t_ = 0.0;
    double walk_left_ = 0.0, walk_len_ = 1.0;
    float walk_from_ = 0.0f, walk_to_ = 0.0f;
    int walk_param_ = -1;
    int last_motion_ = kMotionOff;
    float cur_az_ = 0.0f, cur_el_ = 0.0f, cur_dist_ = 1.0f;
    std::atomic<float> retrig_fade_ms_{100.0f};
    std::atomic<int> req_{kNone};
    std::array<GrainViz, kMaxLayerViz> viz_{};
    bool viz_dirty_ = false;
};

}  // namespace sustain
}  // namespace gramsci

#endif
