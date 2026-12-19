/**
 * @file gr_amb_pts.h
 * @brief Ambisonics <-> "plain" point feeds: layouts of P points on the sphere and the matrices between a
 *        (N+1)^2 channel Ambisonics signal and P ordinary signals (the generalization of B-format <-> A-format).
 *
 * Encode (Ambisonics -> feeds):  s_p = sum_k Y_k(p) a_k           (E, P x K, SN3D harmonics)
 * Decode (feeds -> Ambisonics):  a   = pinv(E) s                   (D, K x P)
 * With P >= K points and a full-rank E, D E = I: the round trip is exact. An omnidirectional signal (W only)
 * appears with unit gain on every feed; a plane wave from the direction of a point appears there with gain
 * sum_l P_l(1) = N + 1.
 *
 * Layouts: tetra (the A-format tetrahedron FLU FRD BLD BRU, order 1 only), opt (Riesz energy minimization from a
 * Fibonacci start: well spread points, deterministic), fib (Fibonacci spiral). For P = K the points are not a
 * spherical t-design (there is none with so few points beyond order 1) but the matrix is well conditioned; the
 * condition number of the harmonics matrix (N3D scaling) is reported.
 */
#pragma once

#include "gr_amb.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace gramsci {
namespace amb {

constexpr double kPtsPi = 3.14159265358979323846;

// Own small vector type: gr_amb_design.h and gr_amb_xform.h define incompatible Vec3 types in this namespace
struct PVec {
    double x = 0.0, y = 0.0, z = 0.0;
};
inline double dot(const PVec& a, const PVec& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline double norm(const PVec& a) { return std::sqrt(dot(a, a)); }
inline PVec normalized(const PVec& a) {
    const double n = norm(a);
    return n > 1e-12 ? PVec{a.x / n, a.y / n, a.z / n} : PVec{1.0, 0.0, 0.0};
}

inline void pointAngles(const PVec& v, double& azDeg, double& elDeg) {
    azDeg = std::atan2(v.y, v.x) * 180.0 / kPtsPi;
    elDeg = std::asin(std::clamp(v.z, -1.0, 1.0)) * 180.0 / kPtsPi;
    if (std::fabs(azDeg) < 1e-9) azDeg = 0.0;
    if (std::fabs(elDeg) < 1e-9) elDeg = 0.0;
}

// Real spherical harmonics (ACN order, SN3D, no Condon-Shortley phase) up to `order` in double precision
inline void harmonicsSN3D(int order, const PVec& v, double* out) {
    const double phi = std::atan2(v.y, v.x), ct = std::clamp(v.z, -1.0, 1.0), st = std::sqrt(std::max(0.0, 1.0 - ct * ct));
    for (int m = 0; m <= order; ++m) {
        double pmm = 1.0;
        for (int i = 1; i <= m; ++i) pmm *= (2 * i - 1) * st;
        double p[kMaxOrder + 2];
        p[m] = pmm;
        if (m + 1 <= order) p[m + 1] = ct * (2 * m + 1) * pmm;
        for (int l = m + 2; l <= order; ++l) p[l] = (ct * (2 * l - 1) * p[l - 1] - (l + m - 1) * p[l - 2]) / (l - m);
        for (int l = m; l <= order; ++l) {
            double r = 1.0;                                    // (l-m)! / (l+m)!
            for (int i = l - m + 1; i <= l + m; ++i) r /= i;
            const double nrm = std::sqrt((m == 0 ? 1.0 : 2.0) * r) * p[l];
            out[l * l + l + m] = nrm * std::cos(m * phi);
            if (m > 0) out[l * l + l - m] = nrm * std::sin(m * phi);
        }
    }
}

// In-place inverse of an n x n matrix (Gauss-Jordan, partial pivoting); false when singular
inline bool invertSquare(std::vector<double>& a, int n) {
    std::vector<double> inv(static_cast<size_t>(n) * n, 0.0);
    for (int i = 0; i < n; ++i) inv[static_cast<size_t>(i) * n + i] = 1.0;
    for (int c = 0; c < n; ++c) {
        int piv = c;
        for (int r = c + 1; r < n; ++r)
            if (std::fabs(a[static_cast<size_t>(r) * n + c]) > std::fabs(a[static_cast<size_t>(piv) * n + c])) piv = r;
        if (std::fabs(a[static_cast<size_t>(piv) * n + c]) < 1e-13) return false;
        if (piv != c)
            for (int k = 0; k < n; ++k) {
                std::swap(a[static_cast<size_t>(piv) * n + k], a[static_cast<size_t>(c) * n + k]);
                std::swap(inv[static_cast<size_t>(piv) * n + k], inv[static_cast<size_t>(c) * n + k]);
            }
        const double d = 1.0 / a[static_cast<size_t>(c) * n + c];
        for (int k = 0; k < n; ++k) {
            a[static_cast<size_t>(c) * n + k] *= d;
            inv[static_cast<size_t>(c) * n + k] *= d;
        }
        for (int r = 0; r < n; ++r) {
            if (r == c) continue;
            const double f = a[static_cast<size_t>(r) * n + c];
            if (f == 0.0) continue;
            for (int k = 0; k < n; ++k) {
                a[static_cast<size_t>(r) * n + k] -= f * a[static_cast<size_t>(c) * n + k];
                inv[static_cast<size_t>(r) * n + k] -= f * inv[static_cast<size_t>(c) * n + k];
            }
        }
    }
    a.swap(inv);
    return true;
}

enum class PtsLayout { Auto, Tetra, Opt, Fib };

inline const char* ptsLayoutName(PtsLayout l) {
    switch (l) {
        case PtsLayout::Tetra: return "tetra";
        case PtsLayout::Opt:   return "opt";
        case PtsLayout::Fib:   return "fib";
        default:               return "auto";
    }
}

inline bool parsePtsLayout(const std::string& s, PtsLayout& out) {
    if (s == "auto") out = PtsLayout::Auto;
    else if (s == "tetra" || s == "tetrahedron") out = PtsLayout::Tetra;
    else if (s == "opt" || s == "riesz") out = PtsLayout::Opt;
    else if (s == "fib" || s == "fibonacci") out = PtsLayout::Fib;
    else return false;
    return true;
}

inline std::vector<PVec> fibonacciPoints(int n) {
    std::vector<PVec> p(static_cast<size_t>(n));
    const double golden = kPtsPi * (3.0 - std::sqrt(5.0));
    for (int i = 0; i < n; ++i) {
        const double z = n == 1 ? 0.0 : 1.0 - 2.0 * (i + 0.5) / n;
        const double r = std::sqrt(std::max(0.0, 1.0 - z * z));
        p[static_cast<size_t>(i)] = PVec{r * std::cos(golden * i), r * std::sin(golden * i), z};
    }
    return p;
}

// Minimizes sum 1/|pi - pj| over the sphere (projected gradient with a backtracking step); deterministic
inline std::vector<PVec> riesz(std::vector<PVec> p) {
    const int n = static_cast<int>(p.size());
    if (n < 3) return p;
    auto energy = [&](const std::vector<PVec>& q) {
        double e = 0.0;
        for (int i = 0; i < n; ++i)
            for (int j = i + 1; j < n; ++j) {
                const PVec d{q[i].x - q[j].x, q[i].y - q[j].y, q[i].z - q[j].z};
                e += 1.0 / std::max(1e-9, norm(d));
            }
        return e;
    };
    double eta = 0.05 / std::sqrt(static_cast<double>(n)), e0 = energy(p);
    std::vector<PVec> f(static_cast<size_t>(n)), q(static_cast<size_t>(n));
    for (int it = 0; it < 600; ++it) {
        double fmax = 0.0;
        for (int i = 0; i < n; ++i) {
            PVec a{0, 0, 0};
            for (int j = 0; j < n; ++j) {
                if (j == i) continue;
                const PVec d{p[i].x - p[j].x, p[i].y - p[j].y, p[i].z - p[j].z};
                const double r = std::max(1e-9, norm(d)), k = 1.0 / (r * r * r);
                a.x += d.x * k; a.y += d.y * k; a.z += d.z * k;
            }
            const double rad = dot(a, p[i]);                       // keep the tangential part
            a = PVec{a.x - rad * p[i].x, a.y - rad * p[i].y, a.z - rad * p[i].z};
            f[static_cast<size_t>(i)] = a;
            fmax = std::max(fmax, norm(a));
        }
        if (fmax < 1e-10) break;
        for (int tries = 0; tries < 30; ++tries) {
            for (int i = 0; i < n; ++i) {
                const PVec c{p[i].x + eta * f[i].x / fmax, p[i].y + eta * f[i].y / fmax, p[i].z + eta * f[i].z / fmax};
                q[static_cast<size_t>(i)] = normalized(c);
            }
            const double e1 = energy(q);
            if (e1 <= e0) { p = q; e0 = e1; eta *= 1.2; break; }
            eta *= 0.5;
        }
    }
    return p;
}

// A-format tetrahedron: front-left-up, front-right-down, back-left-down, back-right-up
inline std::vector<PVec> tetraPoints() {
    return {normalized(PVec{1, 1, 1}), normalized(PVec{1, -1, -1}), normalized(PVec{-1, 1, -1}), normalized(PVec{-1, -1, 1})};
}

inline int ptsMax() { return 256; }

// Points for an order and a count (count < K is raised to K); `used` receives the layout really applied
inline std::vector<PVec> makePoints(int order, int count, PtsLayout layout, PtsLayout* used = nullptr) {
    const int K = channelsForOrder(order);
    const int P = std::max(K, count);
    PtsLayout l = layout;
    if (l == PtsLayout::Tetra && !(order == 1 && P == 4)) l = PtsLayout::Auto;      // tetra only fits order 1
    if (l == PtsLayout::Auto) l = (order == 1 && P == 4) ? PtsLayout::Tetra : PtsLayout::Opt;
    if (used) *used = l;
    if (P == 1) return {PVec{1, 0, 0}};
    if (l == PtsLayout::Tetra) return tetraPoints();
    if (l == PtsLayout::Fib) return fibonacciPoints(P);
    return riesz(fibonacciPoints(P));
}

struct PtsMatrices {
    int order = 0, K = 1, P = 1;
    std::vector<PVec> pts;
    std::vector<float> enc;   // P x K, row-major: feed p = sum_k enc[p*K+k] * a_k (a in the chosen normalization)
    std::vector<float> dec;   // K x P
    double cond = 1.0;        // condition number of the harmonics matrix (N3D scaling)
    PtsLayout layout = PtsLayout::Auto;
    bool ok = false;
};

// Largest and smallest singular value ratio of the P x K matrix y (row-major) by power iteration on y^T y
inline double conditionNumber(const std::vector<double>& y, int P, int K) {
    std::vector<double> g(static_cast<size_t>(K) * K, 0.0);
    for (int i = 0; i < K; ++i)
        for (int j = 0; j < K; ++j) {
            double s = 0.0;
            for (int p = 0; p < P; ++p) s += y[static_cast<size_t>(p) * K + i] * y[static_cast<size_t>(p) * K + j];
            g[static_cast<size_t>(i) * K + j] = s;
        }
    auto power = [&](const std::vector<double>& m) {
        std::vector<double> v(static_cast<size_t>(K)), w(static_cast<size_t>(K));
        for (int i = 0; i < K; ++i) v[static_cast<size_t>(i)] = 1.0 + 0.1 * i;
        double lam = 1.0;
        for (int it = 0; it < 300; ++it) {
            double nrm = 0.0;
            for (int i = 0; i < K; ++i) {
                double s = 0.0;
                for (int j = 0; j < K; ++j) s += m[static_cast<size_t>(i) * K + j] * v[static_cast<size_t>(j)];
                w[static_cast<size_t>(i)] = s;
                nrm += s * s;
            }
            lam = std::sqrt(nrm);
            if (lam < 1e-300) return 0.0;
            for (int i = 0; i < K; ++i) v[static_cast<size_t>(i)] = w[static_cast<size_t>(i)] / lam;
        }
        return lam;
    };
    const double hi = power(g);
    std::vector<double> gi = g;
    if (!invertSquare(gi, K)) return 1e30;
    const double lo = 1.0 / std::max(1e-300, power(gi));
    return std::sqrt(hi / std::max(1e-300, lo));
}

inline PtsMatrices buildPts(int order, int count, PtsLayout layout, Norm norm) {
    PtsMatrices m;
    m.order = std::clamp(order, 0, kMaxOrder);
    m.K = channelsForOrder(m.order);
    m.pts = makePoints(m.order, count, layout, &m.layout);
    m.P = static_cast<int>(m.pts.size());
    const int K = m.K, P = m.P;
    std::vector<double> ysn(static_cast<size_t>(P) * K), yn3(static_cast<size_t>(P) * K);
    for (int p = 0; p < P; ++p) {
        double h[kMaxChannels];
        harmonicsSN3D(m.order, m.pts[static_cast<size_t>(p)], h);
        for (int k = 0; k < K; ++k) {
            ysn[static_cast<size_t>(p) * K + k] = h[k];
            yn3[static_cast<size_t>(p) * K + k] = h[k] * std::sqrt(2.0 * isqrtInt(k) + 1.0);
        }
    }
    // pseudo-inverse of the SN3D matrix (K x P)
    std::vector<double> pin(static_cast<size_t>(K) * P, 0.0);
    if (P == K) {
        std::vector<double> inv = ysn;
        if (!invertSquare(inv, K)) return m;
        pin = inv;
    } else {
        std::vector<double> g(static_cast<size_t>(K) * K, 0.0);
        for (int i = 0; i < K; ++i)
            for (int j = 0; j < K; ++j) {
                double s = 0.0;
                for (int p = 0; p < P; ++p) s += ysn[static_cast<size_t>(p) * K + i] * ysn[static_cast<size_t>(p) * K + j];
                g[static_cast<size_t>(i) * K + j] = s;
            }
        if (!invertSquare(g, K)) return m;
        for (int i = 0; i < K; ++i)
            for (int p = 0; p < P; ++p) {
                double s = 0.0;
                for (int j = 0; j < K; ++j) s += g[static_cast<size_t>(i) * K + j] * ysn[static_cast<size_t>(p) * K + j];
                pin[static_cast<size_t>(i) * P + p] = s;
            }
    }
    m.enc.assign(static_cast<size_t>(P) * K, 0.0f);
    m.dec.assign(static_cast<size_t>(K) * P, 0.0f);
    for (int k = 0; k < K; ++k) {
        const double f = normFactorFromSN3D(norm, k);          // a_norm = f * a_sn3d
        for (int p = 0; p < P; ++p) {
            m.enc[static_cast<size_t>(p) * K + k] = static_cast<float>(ysn[static_cast<size_t>(p) * K + k] / f);
            m.dec[static_cast<size_t>(k) * P + p] = static_cast<float>(f * pin[static_cast<size_t>(k) * P + p]);
        }
    }
    m.cond = conditionNumber(yn3, P, K);
    m.ok = true;
    return m;
}

}  // namespace amb
}  // namespace gramsci
