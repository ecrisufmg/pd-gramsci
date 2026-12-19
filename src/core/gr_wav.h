/**
 * @file gr_wav.h
 * @brief Small reader of multichannel RIFF WAVE files (PCM 8/16/24/32 bit, float 32/64 bit) for impulse
 *        responses, and a windowed sinc resampler for them.
 */

#pragma once

#include "m_pd.h"
#include "gr_fopen.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace gramsci {

struct WavData {
    double rate = 0.0;
    std::vector<std::vector<float>> channels;
    size_t frames() const { return channels.empty() ? 0 : channels.front().size(); }
};

inline bool readWav(const std::string& path, WavData& out, std::string& error, size_t maxFrames = 1u << 20) {
    FILE* f = gramsci::fopenUtf8(path.c_str(), "rb");
    if (!f) { error = "cannot open " + path; return false; }
    std::vector<uint8_t> bytes;
    uint8_t chunk[65536];
    size_t got = 0;
    while ((got = std::fread(chunk, 1, sizeof(chunk), f)) > 0) {
        bytes.insert(bytes.end(), chunk, chunk + got);
        if (bytes.size() > (256u << 20)) break;
    }
    std::fclose(f);

    auto u16 = [&](size_t o) { return static_cast<uint32_t>(bytes[o] | (bytes[o + 1] << 8)); };
    auto u32 = [&](size_t o) { return u16(o) | (u16(o + 2) << 16); };
    if (bytes.size() < 44 || std::memcmp(bytes.data(), "RIFF", 4) || std::memcmp(bytes.data() + 8, "WAVE", 4)) {
        error = path + " is not a WAVE file";
        return false;
    }
    uint32_t format = 0, nch = 0, rate = 0, bits = 0;
    size_t dataAt = 0, dataLen = 0;
    for (size_t o = 12; o + 8 <= bytes.size();) {
        const size_t len = u32(o + 4);
        const size_t body = o + 8;
        if (!std::memcmp(bytes.data() + o, "fmt ", 4) && len >= 16 && body + len <= bytes.size()) {
            format = u16(body);
            nch = u16(body + 2);
            rate = u32(body + 4);
            bits = u16(body + 14);
            if (format == 0xFFFE && len >= 26) format = u16(body + 24);     // WAVE_FORMAT_EXTENSIBLE
        } else if (!std::memcmp(bytes.data() + o, "data", 4)) {
            dataAt = body;
            dataLen = std::min(len, bytes.size() - body);
        }
        o = body + len + (len & 1);
    }
    const bool pcm = format == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32);
    const bool flt = format == 3 && (bits == 32 || bits == 64);
    if (!dataAt || !nch || nch > 1024 || !rate || (!pcm && !flt)) {
        error = path + ": unsupported WAVE format";
        return false;
    }
    const size_t width = bits / 8;
    const size_t frames = dataLen / (width * nch);
    if (!frames || frames > maxFrames) {
        error = path + (frames ? ": file too long for an impulse response" : ": no samples");
        return false;
    }
    out.rate = rate;
    out.channels.assign(nch, std::vector<float>(frames));
    for (size_t i = 0; i < frames; ++i) {
        for (uint32_t c = 0; c < nch; ++c) {
            const uint8_t* p = bytes.data() + dataAt + (i * nch + c) * width;
            float v = 0.0f;
            if (flt && bits == 32) {
                std::memcpy(&v, p, 4);
            } else if (flt) {
                double d = 0.0;
                std::memcpy(&d, p, 8);
                v = static_cast<float>(d);
            } else if (bits == 8) {
                v = (static_cast<int>(p[0]) - 128) / 128.0f;
            } else {
                uint32_t raw = 0;                       // left justified in 32 bits
                for (size_t b = 0; b < width; ++b) raw |= static_cast<uint32_t>(p[b]) << (8 * (4 - width + b));
                v = static_cast<float>(static_cast<int32_t>(raw) / 2147483648.0);
            }
            out.channels[c][i] = std::isfinite(v) ? v : 0.0f;
        }
    }
    return true;
}

// Resamples an impulse response, keeping its frequency response (the samples are scaled by from/to)
inline std::vector<float> resampleImpulse(const std::vector<float>& in, double from, double to) {
    if (in.empty() || !(from > 0.0) || !(to > 0.0) || std::fabs(from - to) < 0.5) return in;
    constexpr double pi = 3.14159265358979323846;
    constexpr int zeros = 32;
    const double ratio = to / from;
    const double cutoff = std::min(1.0, ratio);
    const double reach = zeros / cutoff;
    std::vector<float> out(static_cast<size_t>(std::ceil(in.size() * ratio)));
    for (size_t i = 0; i < out.size(); ++i) {
        const double t = i / ratio;
        const long first = std::max(0L, static_cast<long>(std::ceil(t - reach)));
        const long last = std::min(static_cast<long>(in.size()) - 1, static_cast<long>(std::floor(t + reach)));
        double sum = 0.0;
        for (long k = first; k <= last; ++k) {
            const double x = t - k;
            const double a = pi * cutoff * x;
            const double sinc = std::fabs(a) < 1e-9 ? 1.0 : std::sin(a) / a;
            const double w = 0.42 + 0.5 * std::cos(pi * x / reach) + 0.08 * std::cos(2.0 * pi * x / reach);
            sum += in[static_cast<size_t>(k)] * cutoff * sinc * w;
        }
        out[i] = static_cast<float>(sum / ratio);
    }
    return out;
}

// Resamples multichannel audio using a 4-term Blackman-Harris windowed sinc filter (32 zero-crossings per side,
// quantized to 512 fractional phases with linear interpolation for fast offline processing).
inline bool resampleAudio(const std::vector<std::vector<float>>& in, double from, double to,
                          std::vector<std::vector<float>>& out) {
    if (in.empty() || !(from > 0.0) || !(to > 0.0)) return false;
    if (std::fabs(from - to) < 0.5) { out = in; return true; }
    const size_t nch = in.size();
    const size_t inFrames = in[0].size();
    if (inFrames == 0) { out.assign(nch, {}); return true; }

    constexpr double pi = 3.14159265358979323846;
    constexpr int kZeros = 32;
    constexpr int kPhases = 512;
    const double ratio = to / from;
    const double cutoff = std::min(1.0, ratio);
    const double reach = static_cast<double>(kZeros) / cutoff;
    const int half = static_cast<int>(std::ceil(reach));
    const int taps = 2 * half + 1;

    // Precompute filter kernel for (kPhases + 1) fractional offsets f in [0, 1]
    std::vector<float> table(static_cast<size_t>(kPhases + 1) * static_cast<size_t>(taps), 0.0f);
    for (int p = 0; p <= kPhases; ++p) {
        const double frac = static_cast<double>(p) / static_cast<double>(kPhases);
        double wsum = 0.0;
        float* row = table.data() + static_cast<size_t>(p) * static_cast<size_t>(taps);
        for (int m = -half; m <= half; ++m) {
            const double x = frac - static_cast<double>(m);
            const double ax = std::fabs(x);
            double v = 0.0;
            if (ax < reach) {
                const double a = pi * cutoff * x;
                const double sinc = (std::fabs(a) < 1e-9) ? 1.0 : std::sin(a) / a;
                const double u = pi * x / reach;
                const double win = 0.35875 + 0.48829 * std::cos(u) + 0.14128 * std::cos(2.0 * u) + 0.01168 * std::cos(3.0 * u);
                v = cutoff * sinc * win;
            }
            row[m + half] = static_cast<float>(v);
            wsum += v;
        }
        if (wsum > 1e-9) {
            const float inv = static_cast<float>(1.0 / wsum);
            for (int k = 0; k < taps; ++k) row[k] *= inv;
        }
    }

    const size_t outFrames = std::max<size_t>(1, static_cast<size_t>(std::llround(static_cast<double>(inFrames) * ratio)));
    out.assign(nch, std::vector<float>(outFrames, 0.0f));

    for (size_t i = 0; i < outFrames; ++i) {
        const double t = static_cast<double>(i) / ratio;
        const long i0 = static_cast<long>(std::floor(t));
        const double f = t - static_cast<double>(i0);
        const double pf = f * static_cast<double>(kPhases);
        const int p0 = std::clamp(static_cast<int>(pf), 0, kPhases - 1);
        const float alpha = static_cast<float>(pf - static_cast<double>(p0));
        const float* r0 = table.data() + static_cast<size_t>(p0) * static_cast<size_t>(taps);
        const float* r1 = r0 + taps;

        const long kStart = std::max<long>(0, -half + i0) - i0;
        const long kEnd = std::min<long>(static_cast<long>(inFrames) - 1, half + i0) - i0;
        for (size_t c = 0; c < nch; ++c) {
            const float* src = in[c].data();
            double sum = 0.0;
            for (long m = kStart; m <= kEnd; ++m) {
                const int idx = static_cast<int>(m) + half;
                const float w = r0[idx] + alpha * (r1[idx] - r0[idx]);
                sum += static_cast<double>(src[i0 + m]) * static_cast<double>(w);
            }
            out[c][i] = static_cast<float>(sum);
        }
    }
    return true;
}

}  // namespace gramsci
