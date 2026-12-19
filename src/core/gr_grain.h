/**
 * @file gr_grain.h
 * @brief Granular synthesis core: a fixed pool of grains read from a buffer (Pd arrays), envelope tables, a small
 *        random generator and the panning of one grain to a stereo or multichannel bus. No GUI.
 *
 * Nothing here allocates once init() has run, so the pool can be started and rendered on the audio thread.
 * The buffer is reached through BufferView: this is the only part that knows where the samples live, so a shared
 * buffer registry can replace BufferSource::resolve() without touching the rest.
 */
#ifndef GR_GRAIN_H
#define GR_GRAIN_H

#include "m_pd.h"
#include "gr_buffer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gramsci {
namespace grain {

constexpr int kMaxVoices = 256;        // grains that sound at the same time (the limit can be lower)
constexpr int kReleaseSlots = 64;      // extra slots for grains that are being stolen
constexpr int kMaxOut = 128;           // output channels of one grain (HOA order 9 would be 100)
constexpr int kMaxBufCh = 128;         // channels of the buffer that are read (all a gr.buf~ can have)
constexpr int kEnvSize = 1024;         // points of an envelope table (one more is stored)
constexpr int kStealFade = 96;         // samples of the fast release of a stolen grain

// ------------------------------------------------------------------ envelopes
enum Env { Hann = 0, Triangle, Tukey, Gauss, ExpoDec, ReExpoDec, Sine, Rect, Welch, Blackman, kEnvCount };

inline const char* envName(int e) {
    static const char* const names[kEnvCount] = {"hann", "triangle", "tukey", "gauss", "expodec", "rexpodec",
                                                 "sine", "rect", "welch", "blackman"};
    return e >= 0 && e < kEnvCount ? names[e] : "hann";
}

// -1 when the name is unknown
inline int envFromName(const std::string& s) {
    for (int i = 0; i < kEnvCount; ++i)
        if (s == envName(i)) return i;
    if (s == "hanning") return Hann;
    if (s == "trapezoid") return Tukey;
    if (s == "square") return Rect;
    if (s == "sqrthann" || s == "sqrt_hann" || s == "cos" || s == "cosine") return Sine;
    return -1;
}

inline float envShape(int e, float t) {       // t in [0, 1]
    const float pi = 3.14159265358979323846f;
    switch (e) {
        case Hann: return 0.5f - 0.5f * std::cos(2.0f * pi * t);
        case Triangle: return 1.0f - std::fabs(2.0f * t - 1.0f);
        case Tukey: {                          // flat in the middle, a cosine of 25% at each end
            const float a = 0.25f;
            if (t < a) return 0.5f - 0.5f * std::cos(pi * t / a);
            if (t > 1.0f - a) return 0.5f - 0.5f * std::cos(pi * (1.0f - t) / a);
            return 1.0f;
        }
        case Gauss: { const float x = (t - 0.5f) / 0.17f; return std::exp(-0.5f * x * x); }
        case ExpoDec: {                        // short attack, exponential decay
            const float a = 0.02f;
            if (t < a) return 0.5f - 0.5f * std::cos(pi * t / a);
            return std::exp(-6.0f * (t - a) / (1.0f - a));
        }
        case ReExpoDec: {                      // the reverse: exponential rise, short release
            const float a = 0.02f;
            if (t > 1.0f - a) return 0.5f - 0.5f * std::cos(pi * (1.0f - t) / a);
            return std::exp(-6.0f * (1.0f - a - t) / (1.0f - a));
        }
        case Sine: return std::sin(pi * t);
        case Rect: {                           // flat, with 1.5% fades so that it does not click
            const float a = 0.015f;
            if (t < a) return t / a;
            if (t > 1.0f - a) return (1.0f - t) / a;
            return 1.0f;
        }
        case Welch: { const float x = 2.0f * t - 1.0f; return 1.0f - x * x; }
        case Blackman: return 0.42f - 0.5f * std::cos(2.0f * pi * t) + 0.08f * std::cos(4.0f * pi * t);
        default: return 0.0f;
    }
}

struct EnvTables {
    float t[kEnvCount][kEnvSize + 1];
    EnvTables() {
        for (int e = 0; e < kEnvCount; ++e) {
            for (int i = 0; i <= kEnvSize; ++i)
                t[e][i] = std::clamp(envShape(e, static_cast<float>(i) / static_cast<float>(kEnvSize)), 0.0f, 1.0f);
        }
    }
};

inline const EnvTables& envTables() {
    static const EnvTables tables;
    return tables;
}

// ------------------------------------------------------------------ random numbers
struct Rng {
    uint32_t s = 2463534242u;
    void seed(uint32_t v) { s = v ? v : 2463534242u; for (int i = 0; i < 4; ++i) next(); }
    uint32_t next() {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
    float uni() { return static_cast<float>(next() >> 8) * (1.0f / 16777216.0f); }      // [0, 1)
    float bi() { return uni() * 2.0f - 1.0f; }                                           // [-1, 1)
};

// ------------------------------------------------------------------ the buffer
struct BufferView {
    const t_word* vec[kMaxBufCh] = {};
    int nch = 0;
    int frames = 0;                // frames common to all channels
    float sr = 0.0f;               // buffer sample rate (0 = unknown / match Pd)
};

// Where the samples come from: the shared buffer registry (gr_buffer.h). A name is a [gr.buf~] (of the same patch,
// or global) or plain Pd arrays: "<name>-0", "<name>-1"... or a single array "<name>". Pd thread: resolve(), poll(),
// release(). Audio thread: view().
class BufferSource {
public:
    std::string name;

    // Pd thread: finds the buffer again (also claims a reader slot in a [gr.buf~], whose display then shows us)
    bool resolve(const std::string& nm, const std::string& zero, const void* who) {
        name = nm;
        link_.name = nm;
        link_.zero = zero;
        link_.rebind(who);
        return channels() > 0;
    }

    // Pd thread, now and then: a buffer that appeared, moved or went away
    bool poll(const void* who) { return link_.poll(who); }

    void release(const void* who) { link_.release(who); }

    int channels() const {
        auto b = link_.get();
        return b && b->ok() ? std::min(b->channels(), kMaxBufCh) : 0;
    }

    // [gr.buf~] that holds the samples, if it is one (to report the grains to its display)
    std::shared_ptr<buffer::Node> node() const { return link_.node(); }
    int slot() const { return link_.slot(); }

    void setArraySr(float hz, const void* who) {
        link_.array_sr = hz;
        link_.rebind(who);
    }

    // Fills the pointers for one block: no locks, no allocation
    bool view(BufferView& v) const {
        v.nch = 0;
        v.frames = 0;
        v.sr = 0.0f;
        auto b = link_.get();
        if (!b) return false;
        int frames = 1 << 30;
        const int n = std::min(b->channels(), kMaxBufCh);
        for (int c = 0; c < n; ++c) {
            const buffer::Chan ch = buffer::chanOf(b->ga[static_cast<size_t>(c)]);
            if (!ch.v) break;
            v.vec[v.nch++] = ch.v;
            frames = std::min(frames, ch.n);
        }
        if (v.nch == 0) return false;
        v.frames = frames;
        v.sr = b->sourceSr(0.0f);
        return true;
    }

private:
    buffer::Link link_;
};

// ------------------------------------------------------------------ one grain
struct Grain {
    bool on = false;
    bool releasing = false;
    int delay = 0;                 // samples before it starts sounding
    int age = 0;
    int len = 0;                   // samples
    int release = 0;               // samples left of the fast release
    double pos = 0.0;              // read position, in frames
    double inc = 1.0;              // frames per sample
    float env_pos = 0.0f;
    float env_inc = 0.0f;
    int env = 0;
    bool env_rev = false;          // envelope read backwards (asymmetric envelopes)
    int chan = -1;                 // buffer channel; -1 = all of them, averaged
    float gain = 1.0f;
    uint64_t id = 0;
    double start_norm = 0.0;       // for the display
    double span_norm = 0.0;
    float azi = 0.0f, el = 0.0f, rho = 1.0f, spread = 0.0f;
    int nz = 0;                    // output channels with a gain
    uint8_t idx[kMaxOut];
    float coef[kMaxOut];
};

// Equal-power panning of a mono grain across `n` output channels in a line: pan -1 is channel 0, +1 the last one
inline void panCoefs(Grain& g, float pan, int n) {
    g.nz = 0;
    if (n <= 1) { g.idx[0] = 0; g.coef[0] = 1.0f; g.nz = 1; return; }
    const float p = (std::clamp(pan, -1.0f, 1.0f) + 1.0f) * 0.5f * static_cast<float>(n - 1);
    const int i = std::min(static_cast<int>(p), n - 2);
    const float f = p - static_cast<float>(i);
    const float pi2 = 1.57079632679489661923f;
    g.idx[0] = static_cast<uint8_t>(i);
    g.coef[0] = std::cos(f * pi2);
    g.idx[1] = static_cast<uint8_t>(i + 1);
    g.coef[1] = std::sin(f * pi2);
    g.nz = 2;
}

// Keeps the non-zero gains of `n` values
inline void denseCoefs(Grain& g, const float* v, const int* channel, int n, int outChannels) {
    g.nz = 0;
    for (int i = 0; i < n; ++i) {
        const int c = channel ? channel[i] : i;
        if (c < 0 || c >= outChannels || c >= kMaxOut) continue;
        if (v[i] == 0.0f) continue;
        g.idx[g.nz] = static_cast<uint8_t>(c);
        g.coef[g.nz] = v[i];
        ++g.nz;
    }
}

// ------------------------------------------------------------------ the pool
class Pool {
public:
    int limit = 32;                // grains that may sound at once
    bool steal = false;            // when full: the oldest one makes room (otherwise the new one is dropped)
    bool loop = false;             // positions past the ends of the buffer wrap around
    int interp = 2;                // 0 none, 1 linear, 2 cubic
    uint32_t dropped = 0;          // grains that did not start since the last reset of the count

    // `most`: the largest limit; an object that spends one grain per channel on a wide bus needs more than kMaxVoices
    void init(int most = kMaxVoices) {
        most_ = std::max(1, most);
        grains_.assign(static_cast<size_t>(most_ + kReleaseSlots), Grain());
        tmp_.assign(8192, 0.0f);
        counter_ = 0;
    }

    void prepare(int block) {
        if (static_cast<int>(tmp_.size()) < block) tmp_.assign(static_cast<size_t>(block), 0.0f);
    }

    int count() const {
        int n = 0;
        for (const auto& g : grains_) n += g.on && !g.releasing;
        return n;
    }

    int capacity() const { return static_cast<int>(grains_.size()); }
    const Grain& at(int i) const { return grains_[static_cast<size_t>(i)]; }

    void clear() { for (auto& g : grains_) g.on = false; }

    // Fast release of every grain
    void stopAll() {
        for (auto& g : grains_)
            if (g.on && !g.releasing) { g.releasing = true; g.release = kStealFade; }
    }

    // Resizes active grains in real time while keeping their normalized envelope phase continuous
    void rescaleActive(int new_len) {
        if (new_len < 8) new_len = 8;
        const float env_sz = static_cast<float>(kEnvSize);
        for (auto& g : grains_) {
            if (!g.on || g.releasing) continue;
            const float phase = std::clamp(g.env_pos / env_sz, 0.0f, 1.0f);
            g.len = new_len;
            g.env_inc = env_sz / static_cast<float>(new_len);
            g.age = std::min(new_len, static_cast<int>(std::lround(phase * static_cast<float>(new_len))));
        }
    }

    // A free slot for a new grain, or null (a stolen grain is released and its slot is not reused at once)
    Grain* alloc() {
        Grain* freeSlot = nullptr;
        Grain* oldest = nullptr;
        int active = 0;
        for (auto& g : grains_) {
            if (!g.on) { if (!freeSlot) freeSlot = &g; continue; }
            if (g.releasing) continue;
            ++active;
            if (!oldest || g.id < oldest->id) oldest = &g;
        }
        if (active >= std::clamp(limit, 1, most_)) {
            if (!steal || !oldest) { ++dropped; return nullptr; }
            oldest->releasing = true;
            oldest->release = kStealFade;
        }
        if (!freeSlot) { ++dropped; return nullptr; }
        freeSlot->on = true;
        freeSlot->releasing = false;
        freeSlot->age = 0;
        freeSlot->id = ++counter_;
        return freeSlot;
    }

    // Adds every grain to the outputs for n samples
    void render(float* const* out, int nout, int n, const BufferView& buf, float level) {
        if (buf.nch <= 0 || buf.frames < 2) {
            for (auto& g : grains_) g.on = false;      // nothing to read: grains end
            return;
        }
        const EnvTables& E = envTables();
        const double N = static_cast<double>(buf.frames);
        float* tmp = tmp_.data();
        for (auto& g : grains_) {
            if (!g.on) continue;
            int i0 = 0;
            if (g.delay > 0) {
                if (g.delay >= n) { g.delay -= n; continue; }
                i0 = g.delay;
                g.delay = 0;
            }
            const float* env = E.t[std::clamp(g.env, 0, kEnvCount - 1)];
            double p = g.pos;
            float ep = g.env_pos;
            int age = g.age;
            int i = i0;
            for (; i < n; ++i) {
                if (age >= g.len) { g.on = false; break; }
                // position
                if (loop) {
                    if (p >= N) p -= N * std::floor(p / N);
                    else if (p < 0.0) p += N * std::ceil(-p / N);
                } else if (p < 0.0 || p > N - 1.0) {
                    g.on = false;
                    break;
                }
                const int ip = std::min(static_cast<int>(p), buf.frames - 1);
                const float fr = static_cast<float>(p - ip);
                float s;
                if (g.chan >= 0 && g.chan < buf.nch) s = read(buf.vec[g.chan], buf.frames, ip, fr);
                else {
                    s = 0.0f;
                    for (int c = 0; c < buf.nch; ++c) s += read(buf.vec[c], buf.frames, ip, fr);
                    s /= static_cast<float>(buf.nch);
                }
                const float epr = g.env_rev ? static_cast<float>(kEnvSize) - ep : ep;
                const int ei = static_cast<int>(epr);
                const float ef = epr - static_cast<float>(ei);
                float e = env[ei] + (env[std::min(ei + 1, kEnvSize)] - env[ei]) * ef;
                if (g.releasing) {
                    e *= static_cast<float>(g.release) / static_cast<float>(kStealFade);
                    if (--g.release <= 0) { g.on = false; tmp[i] = 0.0f; ++i; break; }
                }
                tmp[i] = s * e * g.gain;
                p += g.inc;
                ep = std::min(ep + g.env_inc, static_cast<float>(kEnvSize));
                ++age;
            }
            const int i1 = i;                    // samples written: tmp[i0 .. i1)
            g.pos = p;
            g.env_pos = ep;
            g.age = age;
            if (age >= g.len) g.on = false;
            for (int k = 0; k < g.nz; ++k) {
                const int c = g.idx[k];
                if (c >= nout) continue;
                const float a = g.coef[k] * level;
                float* o = out[c];
                for (int s = i0; s < i1; ++s) o[s] += a * tmp[s];
            }
        }
    }

private:
    float read(const t_word* v, int frames, int ip, float fr) const {
        if (interp == 0) return v[ip].w_float;
        auto at = [&](int i) -> float {
            if (loop) { i %= frames; if (i < 0) i += frames; }
            else i = std::clamp(i, 0, frames - 1);
            return v[i].w_float;
        };
        if (interp == 1) {
            const float a = v[ip].w_float, b = at(ip + 1);
            return a + (b - a) * fr;
        }
        const float y0 = at(ip - 1), y1 = v[ip].w_float, y2 = at(ip + 1), y3 = at(ip + 2);
        const float c1 = 0.5f * (y2 - y0);
        const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        return ((c3 * fr + c2) * fr + c1) * fr + y1;
    }

    int most_ = kMaxVoices;
    std::vector<Grain> grains_;
    std::vector<float> tmp_;
    uint64_t counter_ = 0;
};

}  // namespace grain
}  // namespace gramsci

#endif
