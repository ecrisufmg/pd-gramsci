/**
 * @file gr_panlaw.h
 * @brief Panning laws: DBAP (plane and 3D), pairwise on a ring (2D VBAP and equal power) and spherical VBAP.
 *        No GUI. The functions that write to a `float*` do not allocate, so they can be called per source or
 *        per grain; triangulating the speakers (rebuildHull) does, and is done when the speakers change.
 */
#ifndef GR_PANLAW_H
#define GR_PANLAW_H

#include "gr_amb_design.h"
#include "gr_spk.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace gramsci {
namespace panlaw {

constexpr int kMaxSpeakers = amb::kMaxSpeakers;

// ------------------------------------------------------------------ DBAP

// d: squared distance (blur included, never 0) from the source to each speaker; overwritten. a: exponent of the
// law, rolloff / 6.02 dB. weight may be null. The squared gains add up to `scale` squared.
inline void dbapFromDistances(double* d, const float* weight, int n, double a, double scale, float* out) {
    if (n <= 0) return;
    const double nearest = *std::min_element(d, d + n);
    double sum = 0.0;
    for (int i = 0; i < n; ++i) {
        d[i] = std::pow(d[i] / nearest, -0.5 * a);      // relative to the nearest one: no overflow
        if (weight) d[i] *= std::max(0.0f, weight[i]);
        sum += d[i] * d[i];
    }
    const double norm = sum > 0.0 ? scale / std::sqrt(sum) : 0.0;
    for (int i = 0; i < n; ++i) out[i] = static_cast<float>(d[i] * norm);
}

// pts: speaker positions; blur includes the spread of the source; att: distance attenuation (linear)
inline void dbap3D(const spk::Vec3f* pts, const float* weight, int n, spk::Vec3f p, double rolloffDb, double blur,
                   double att, float* out) {
    n = std::min(n, kMaxSpeakers);
    std::array<double, kMaxSpeakers> d;
    for (int i = 0; i < n; ++i) {
        const double dx = p.x - pts[i].x, dy = p.y - pts[i].y, dz = p.z - pts[i].z;
        d[static_cast<size_t>(i)] = std::max(1e-6, dx * dx + dy * dy + dz * dz + blur * blur);
    }
    dbapFromDistances(d.data(), weight, n, std::max(0.0, rolloffDb) / 6.0206, att, out);
}

// the same on the plane; x[i], y[i]: speaker positions
inline void dbap2D(const float* x, const float* y, const float* weight, int n, float px, float py, double rolloffDb,
                   double blur, float* out) {
    n = std::min(n, kMaxSpeakers);
    std::array<double, kMaxSpeakers> d;
    for (int i = 0; i < n; ++i) {
        const double dx = px - x[i], dy = py - y[i];
        d[static_cast<size_t>(i)] = std::max(1e-6, dx * dx + dy * dy + blur * blur);
    }
    dbapFromDistances(d.data(), weight, n, std::max(0.0, rolloffDb) / 6.0206, 1.0, out);
}

// gain of a source `rho` away from the center, outside the circle or sphere of radius 1
inline float distanceGain(float rho, float attDb) {
    return (rho > 1.0f && attDb > 0.0f) ? std::pow(rho, -attDb / 6.0206f) : 1.0f;
}

// ------------------------------------------------------------------ pairs of speakers on a ring

inline float wrap360(float a) {
    a = std::fmod(a, 360.0f);
    return a < 0.0f ? a + 360.0f : a;
}

// the speakers that take part, sorted by azimuth
struct Circle {
    std::array<std::pair<float, int>, kMaxSpeakers> at{};
    int n = 0;
    void clear() { n = 0; }
    void add(float azimuth, int speaker) {
        if (n < kMaxSpeakers) at[static_cast<size_t>(n++)] = {wrap360(azimuth), speaker};
    }
    void sort() { std::sort(at.begin(), at.begin() + n); }
};

// adds the squared gains of the speaker pair around direction `az` (degrees)
inline void addPair(float az, const Circle& c, bool vbap, float* g2, float weight) {
    const int m = c.n;
    if (m == 1) { g2[c.at[0].second] += weight; return; }
    const float a = wrap360(az);
    int j = 0;
    while (j < m && c.at[static_cast<size_t>(j)].first <= a) ++j;
    j %= m;
    const int i = (j + m - 1) % m;
    const auto& first = c.at[static_cast<size_t>(i)];
    const auto& second = c.at[static_cast<size_t>(j)];
    float gap = wrap360(second.first - first.first);
    if (gap < 1e-3f) gap = 360.0f;
    const float rel = std::min(wrap360(a - first.first), gap);
    float gi, gj;
    constexpr float kRadians = spk::kPi / 180.0f;
    if (vbap && gap < 179.9f) {
        gi = std::sin((gap - rel) * kRadians);
        gj = std::sin(rel * kRadians);
    } else {   // equal power; also across the open side of a layout, where VBAP has no solution
        const float t = rel / gap * spk::kPi * 0.5f;
        gi = std::cos(t);
        gj = std::sin(t);
    }
    const float sum = gi * gi + gj * gj;
    if (sum < 1e-12f) return;
    g2[first.second] += weight * gi * gi / sum;
    g2[second.second] += weight * gj * gj / sum;
}

// n speakers in all (those left out of the circle get 0). spread: 0..1 is an arc of up to 360 degrees; inside the
// circle (rho < 1) the source opens up, until all speakers of the ring are equal at the center.
inline void ring(const Circle& c, bool vbap, float az, float spread, float rho, int n, float* out) {
    n = std::min(n, kMaxSpeakers);
    std::fill(out, out + n, 0.0f);
    if (c.n <= 0) return;
    std::array<float, kMaxSpeakers> g2{};
    const float half = std::min(180.0f, spread * 180.0f);
    const int k = half < 0.5f ? 1 : 33;           // spread: the power average of directions around the source
    for (int q = 0; q < k; ++q) {
        const float off = k == 1 ? 0.0f : half * (2.0f * (static_cast<float>(q) + 0.5f) / static_cast<float>(k) - 1.0f);
        addPair(az + off, c, vbap, g2.data(), 1.0f / static_cast<float>(k));
    }
    const float in = std::min(1.0f, rho);
    for (int q = 0; q < c.n; ++q) {
        const int i = c.at[static_cast<size_t>(q)].second;
        if (i < n) out[i] = std::sqrt(in * g2[static_cast<size_t>(i)] + (1.0f - in) / static_cast<float>(c.n));
    }
}

// ------------------------------------------------------------------ spherical VBAP

struct VbapHull {
    bool valid = false;
    amb::TriangulatedHull hull;
};

// Triangulation used by VBAP: real and imaginary speakers take part; gains refer to the real ones, in list order
inline void rebuildHull(const std::vector<spk::Speaker>& speakers, VbapHull& out) {
    out = {};
    std::vector<amb::Speaker> all;
    int ch = 0;
    for (const auto& s : speakers) {
        amb::Speaker a;
        a.az = static_cast<double>(s.az);
        a.el = static_cast<double>(s.el);
        a.imaginary = s.imaginary;
        a.channel = s.imaginary ? -1 : ch++;
        a.gain = s.imaginary ? static_cast<double>(s.gain) : 1.0;
        all.push_back(a);
    }
    if (ch == 0) return;
    std::string err;
    out.valid = amb::buildTriangulatedHull(all, 1.0, out.hull, err);
}

// gains of the nReal speakers for a source in direction (az, el); false if the hull cannot serve them
inline bool vbap3D(const spk::Source& s, const VbapHull& vh, int nReal, float attDb, float* out) {
    if (nReal <= 0 || nReal > kMaxSpeakers || !vh.valid || vh.hull.realCount != nReal) return false;
    std::fill(out, out + nReal, 0.0f);
    const amb::Vec3 u = amb::direction(static_cast<double>(s.az), static_cast<double>(s.el));
    const amb::Triangle* best = nullptr;
    double bestMin = -1e30;
    std::array<double, 3> bestG{};
    for (const amb::Triangle& t : vh.hull.triangles) {
        const std::array<double, 3> a{amb::dot(t.inv[0], u), amb::dot(t.inv[1], u), amb::dot(t.inv[2], u)};
        const double lowest = std::min({a[0], a[1], a[2]});
        if (lowest > bestMin) {
            bestMin = lowest;
            best = &t;
            bestG = a;
            if (lowest >= 0.0) break;
        }
    }
    if (!best) return true;
    double e = 0.0;
    for (double& v : bestG) { v = v > 1e-6 ? v : 0.0; e += v * v; }     // rounding noise is not a gain
    if (e > 0.0) {
        const double inv = 1.0 / std::sqrt(e);
        for (double& v : bestG) v *= inv;
    }
    for (int a = 0; a < 3; ++a) {
        const int q = best->v[static_cast<size_t>(a)];
        const double share = vh.hull.row[static_cast<size_t>(q)] >= 0 ? 1.0 : vh.hull.keep[static_cast<size_t>(q)];
        const auto& d = vh.hull.down[static_cast<size_t>(q)];
        for (int m = 0; m < nReal; ++m)
            out[m] += static_cast<float>(bestG[static_cast<size_t>(a)] * share * d[static_cast<size_t>(m)]);
    }
    if (s.spread > 0.0f) {
        const float k = std::clamp(s.spread, 0.0f, 1.0f);
        const float uGain = 1.0f / std::sqrt(static_cast<float>(nReal));
        for (int m = 0; m < nReal; ++m) out[m] = out[m] * (1.0f - k) + uGain * k;
    }
    float gsum = 0.0f;
    for (int m = 0; m < nReal; ++m) gsum += out[m] * out[m];
    if (gsum > 0.0f) {
        const float inv = 1.0f / std::sqrt(gsum);
        for (int m = 0; m < nReal; ++m) out[m] *= inv;
    }
    const float in = std::clamp(s.r, 0.0f, 1.0f);
    if (in < 1.0f) {
        const float spreadFloor = (1.0f - in) / static_cast<float>(nReal);
        for (int m = 0; m < nReal; ++m)
            out[m] = std::sqrt(in * out[m] * out[m] + spreadFloor);
    }
    const float att = distanceGain(s.r, attDb);
    if (att != 1.0f)
        for (int m = 0; m < nReal; ++m) out[m] *= att;
    return true;
}

// ------------------------------------------------------------------ over a list of speakers (allocate)

// DBAP over the real speakers; the spread of the source adds to the blur
inline std::vector<float> computeDbap3D(const spk::Source& s, const std::vector<spk::Speaker>& speakers,
                                        float rolloffDb, float blur, float attDb) {
    std::vector<spk::Vec3f> pts;
    std::vector<float> weight;
    for (const auto& sp : speakers) {
        if (sp.imaginary || static_cast<int>(pts.size()) >= kMaxSpeakers) continue;
        pts.push_back(spk::toWorld(sp.az, sp.el, sp.r));
        weight.push_back(sp.weight);
    }
    std::vector<float> gains(pts.size(), 0.0f);
    if (pts.empty()) return gains;
    const spk::Vec3f p = spk::toWorld(s.az, s.el, s.r);
    const double r = std::sqrt(static_cast<double>(p.x * p.x + p.y * p.y + p.z * p.z));
    const double att = (r > 1.0 && attDb > 0.0f) ? std::pow(r, -attDb / 6.0206) : 1.0;
    dbap3D(pts.data(), weight.data(), static_cast<int>(pts.size()), p, rolloffDb,
           static_cast<double>(blur) + std::max(0.0f, s.spread), att, gains.data());
    return gains;
}

// VBAP on the triangulated speakers; falls back to DBAP, and says so, if they cannot be triangulated
inline std::vector<float> computeVbap3D(const spk::Source& s, const std::vector<spk::Speaker>& speakers,
                                        const VbapHull& vh, float rolloffDb, float blur, float attDb,
                                        bool* fellBack = nullptr) {
    if (fellBack) *fellBack = false;
    int nReal = 0;
    for (const auto& sp : speakers) if (!sp.imaginary) ++nReal;
    if (nReal == 0) return {};
    std::vector<float> gains(static_cast<size_t>(nReal), 0.0f);
    if (vbap3D(s, vh, nReal, attDb, gains.data())) return gains;
    if (fellBack) *fellBack = true;
    return computeDbap3D(s, speakers, rolloffDb, blur, attDb);
}

}  // namespace panlaw
}  // namespace gramsci

#endif
