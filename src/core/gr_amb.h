/**
 * @file gr_amb.h
 * @brief Shared Ambisonics math, normalizations, distance law and parameter easing (ACN, orders 0..8)
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

namespace gramsci {
namespace amb {

constexpr int kMaxOrder = 8;
constexpr int kMaxChannels = (kMaxOrder + 1) * (kMaxOrder + 1);   // 81
constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kInvSqrt2 = 0.70710678118654752440f;

enum class Norm { SN3D = 0, N3D = 1, MaxN = 2 };

inline const char* normName(Norm n) {
    switch (n) {
        case Norm::N3D:  return "n3d";
        case Norm::MaxN: return "maxn";
        default:         return "sn3d";
    }
}

inline bool parseNorm(const char* s, Norm& out) {
    if (!s) return false;
    if (!std::strcmp(s, "sn3d") || !std::strcmp(s, "SN3D") || !std::strcmp(s, "ambix")) {
        out = Norm::SN3D;
        return true;
    }
    if (!std::strcmp(s, "n3d") || !std::strcmp(s, "N3D")) {
        out = Norm::N3D;
        return true;
    }
    if (!std::strcmp(s, "maxn") || !std::strcmp(s, "MaxN") || !std::strcmp(s, "maxN") ||
        !std::strcmp(s, "fuma") || !std::strcmp(s, "FuMa")) {
        out = Norm::MaxN;
        return true;
    }
    return false;
}

inline constexpr int channelsForOrder(int order) {
    return (order + 1) * (order + 1);
}

inline int isqrtInt(int x) {
    if (x <= 0) return 0;
    int r = static_cast<int>(std::sqrt(static_cast<double>(x)));
    while ((r + 1) * (r + 1) <= x) ++r;
    while (r * r > x) --r;
    return r;
}

inline int orderFromChannels(int nch) {
    return nch > 0 ? isqrtInt(nch) - 1 : 0;
}

inline void acnToLM(int acn, int& l, int& m) {
    l = isqrtInt(acn);
    m = acn - l * (l + 1);
}

// Multipliers from SN3D to MaxN on ACN channels 0..80 (W scaled by 1/sqrt(2); l >= 1 peak-normalized on S^2)
inline constexpr float kSN3DToMaxN[kMaxChannels] = {
    0.707106781f, 1.000000000f, 1.000000000f, 1.000000000f, 1.154700538f, 1.154700538f, 1.000000000f, 1.154700538f, 1.154700538f,
    1.264911064f, 1.341640786f, 1.185854123f, 1.000000000f, 1.185854123f, 1.341640786f, 1.264911064f, 1.352246808f, 1.472139860f,
    1.391331186f, 1.197802702f, 1.000000000f, 1.197802702f, 1.391331186f, 1.472139860f, 1.352246808f, 1.425393290f, 1.574851971f,
    1.534344541f, 1.413425122f, 1.203677891f, 1.000000000f, 1.203677891f, 1.413425122f, 1.534344541f, 1.574851971f, 1.425393290f,
    1.488774737f, 1.660607931f, 1.646413244f, 1.564348499f, 1.425383185f, 1.207006729f, 1.000000000f, 1.207006729f, 1.425383185f,
    1.564348499f, 1.646413244f, 1.660607931f, 1.488774737f, 1.544974559f, 1.734789174f, 1.739627008f, 1.682758770f, 1.581577813f,
    1.432634746f, 1.209076995f, 1.000000000f, 1.209076995f, 1.432634746f, 1.581577813f, 1.682758770f, 1.739627008f, 1.734789174f,
    1.544974559f, 1.595642863f, 1.800497450f, 1.820011640f, 1.781217540f, 1.704486275f, 1.592507150f, 1.437379634f, 1.210452848f,
    1.000000000f, 1.210452848f, 1.437379634f, 1.592507150f, 1.704486275f, 1.781217540f, 1.820011640f, 1.800497450f, 1.595642863f
};

struct Tables {
    float sn3d_to_n3d[kMaxChannels]{};
    float n3d_to_sn3d[kMaxChannels]{};
    float q_mm[kMaxOrder + 1]{};
    float sqrt_2m1[kMaxOrder + 1]{};
    float rec_a[kMaxOrder + 1][kMaxOrder + 1]{};
    float rec_b[kMaxOrder + 1][kMaxOrder + 1]{};

    Tables() {
        for (int acn = 0; acn < kMaxChannels; ++acn) {
            int l = 0, m = 0;
            acnToLM(acn, l, m);
            const double s = std::sqrt(2.0 * l + 1.0);
            sn3d_to_n3d[acn] = static_cast<float>(s);
            n3d_to_sn3d[acn] = static_cast<float>(1.0 / s);
        }
        double q = 1.0;
        for (int m = 0; m <= kMaxOrder; ++m) {
            if (m >= 2) q *= std::sqrt((2.0 * m - 1.0) / (2.0 * m));
            q_mm[m] = static_cast<float>(q);
            sqrt_2m1[m] = static_cast<float>(std::sqrt(2.0 * m + 1.0));
            for (int l = m + 2; l <= kMaxOrder; ++l) {
                const double inv = 1.0 / std::sqrt(static_cast<double>(l * l - m * m));
                rec_a[l][m] = static_cast<float>((2.0 * l - 1.0) * inv);
                rec_b[l][m] = static_cast<float>(std::sqrt(static_cast<double>((l - 1) * (l - 1) - m * m)) * inv);
            }
        }
    }
};

inline const Tables& tables() {
    static const Tables t;
    return t;
}

inline float normFactorFromSN3D(Norm norm, int acn) {
    switch (norm) {
        case Norm::N3D:  return tables().sn3d_to_n3d[acn];
        case Norm::MaxN: return kSN3DToMaxN[acn];
        default:         return 1.0f;
    }
}

// Ambisonic spherical convention: azimuth 0 = +X (front), +90 = +Y (left); elevation +90 = +Z (up)
inline void sphericalToCartesian(float azDeg, float elDeg, float& x, float& y, float& z) {
    const float az = azDeg * kDegToRad;
    const float el = elDeg * kDegToRad;
    const float ce = std::cos(el);
    x = ce * std::cos(az);
    y = ce * std::sin(az);
    z = std::sin(el);
}

// Evaluates real spherical harmonics in ACN channel order with SN3D normalization for unit vector (x, y, z)
inline void evalSN3D(int order, float x, float y, float z, float* out) {
    const Tables& T = tables();
    out[0] = 1.0f;
    if (order <= 0) return;

    float C[kMaxOrder + 1];
    float S[kMaxOrder + 1];
    C[0] = 1.0f;
    S[0] = 0.0f;
    for (int m = 1; m <= order; ++m) {
        C[m] = x * C[m - 1] - y * S[m - 1];
        S[m] = x * S[m - 1] + y * C[m - 1];
    }

    // m = 0 (zonal harmonics)
    {
        float q_prev2 = 1.0f;
        float q_prev1 = z;
        out[2] = q_prev1;
        for (int l = 2; l <= order; ++l) {
            const float q_cur = T.rec_a[l][0] * z * q_prev1 - T.rec_b[l][0] * q_prev2;
            out[l * (l + 1)] = q_cur;
            q_prev2 = q_prev1;
            q_prev1 = q_cur;
        }
    }

    // m >= 1 (sectorial and tesseral harmonics)
    for (int m = 1; m <= order; ++m) {
        const float cm = C[m];
        const float sm = S[m];
        float q_prev2 = T.q_mm[m];
        const int acn_m = m * (m + 1);
        out[acn_m + m] = q_prev2 * cm;
        out[acn_m - m] = q_prev2 * sm;

        if (m + 1 <= order) {
            float q_prev1 = T.sqrt_2m1[m] * z * q_prev2;
            const int l1 = m + 1;
            const int acn_1 = l1 * (l1 + 1);
            out[acn_1 + m] = q_prev1 * cm;
            out[acn_1 - m] = q_prev1 * sm;

            for (int l = m + 2; l <= order; ++l) {
                const float q_cur = T.rec_a[l][m] * z * q_prev1 - T.rec_b[l][m] * q_prev2;
                const int acn_l = l * (l + 1);
                out[acn_l + m] = q_cur * cm;
                out[acn_l - m] = q_cur * sm;
                q_prev2 = q_prev1;
                q_prev1 = q_cur;
            }
        }
    }
}

// Radial interior panning (0 <= rho <= 1) and exterior distance rolloff (rho > 1)
inline void distanceGains(float rho, bool useDist, float rolloffDb, float& gainW, float& gainDir) {
    if (!useDist) {
        gainW = 1.0f;
        gainDir = 1.0f;
        return;
    }
    if (!std::isfinite(rho) || rho < 0.0f) rho = 0.0f;
    if (rho <= 1.0f) {
        gainW = std::sqrt(1.0f - 0.5f * rho);
        gainDir = std::sqrt(0.5f * rho);
    } else if (rolloffDb <= 0.0f) {
        gainW = kInvSqrt2;
        gainDir = kInvSqrt2;
    } else if (std::fabs(rolloffDb - 6.0f) < 1e-4f) {
        gainW = kInvSqrt2 / rho;
        gainDir = gainW;
    } else {
        gainW = kInvSqrt2 * std::pow(rho, -rolloffDb / 6.020599913f);
        gainDir = gainW;
    }
}

inline void evalSourceCoeffs(int order, Norm norm, bool useDist, float rolloffDb, float masterGain,
                             float azDeg, float elDeg, float rho, float* coeffs) {
    if (!std::isfinite(azDeg)) azDeg = 0.0f;
    if (!std::isfinite(elDeg)) elDeg = 0.0f;
    float x = 1.0f, y = 0.0f, z = 0.0f;
    sphericalToCartesian(azDeg, elDeg, x, y, z);
    evalSN3D(order, x, y, z, coeffs);

    float gW = 1.0f, gDir = 1.0f;
    distanceGains(rho, useDist, rolloffDb, gW, gDir);
    gW *= masterGain;
    gDir *= masterGain;

    const int nch = channelsForOrder(order);
    if (norm == Norm::SN3D) {
        coeffs[0] *= gW;
        for (int j = 1; j < nch; ++j) coeffs[j] *= gDir;
    } else if (norm == Norm::N3D) {
        const float* sc = tables().sn3d_to_n3d;
        coeffs[0] *= gW * sc[0];
        for (int j = 1; j < nch; ++j) coeffs[j] *= gDir * sc[j];
    } else {
        coeffs[0] *= gW * kSN3DToMaxN[0];
        for (int j = 1; j < nch; ++j) coeffs[j] *= gDir * kSN3DToMaxN[j];
    }
}

// ============================================================================
// Allocation-free easing curve evaluator (matches gramsci::Easing names)
// ============================================================================

enum class EaseKind {
    Linear = 0, Power,
    SineIn, SineOut, SineInOut,
    QuadIn, QuadOut, QuadInOut,
    CubicIn, CubicOut, CubicInOut,
    QuartIn, QuartOut, QuartInOut,
    QuintIn, QuintOut, QuintInOut,
    ExpoIn, ExpoOut, ExpoInOut,
    CircIn, CircOut, CircInOut,
    BackIn, BackOut, BackInOut,
    ElasticOut, BounceIn, BounceOut,
    Hann
};

struct EaseSpec {
    EaseKind kind = EaseKind::Linear;
    float power = 1.0f;
    float p1 = 0.0f;
    float p2 = 0.0f;
};

inline EaseSpec parseEase(const std::string& mode, float p1 = 0.0f, float p2 = 0.0f) {
    EaseSpec s;
    s.p1 = p1;
    s.p2 = p2;
    if (mode.empty() || mode == "linear" || mode == "line") return s;

    char* endptr = nullptr;
    const float num = std::strtof(mode.c_str(), &endptr);
    if (endptr != mode.c_str() && *endptr == '\0') {
        if (num != 0.0f) {
            s.kind = EaseKind::Power;
            s.power = num;
        }
        return s;
    }

    if (mode == "sine-in")         s.kind = EaseKind::SineIn;
    else if (mode == "sine-out")   s.kind = EaseKind::SineOut;
    else if (mode == "sine-inout") s.kind = EaseKind::SineInOut;
    else if (mode == "quad-in")    s.kind = EaseKind::QuadIn;
    else if (mode == "quad-out")   s.kind = EaseKind::QuadOut;
    else if (mode == "quad-inout") s.kind = EaseKind::QuadInOut;
    else if (mode == "cubic-in")   s.kind = EaseKind::CubicIn;
    else if (mode == "cubic-out")  s.kind = EaseKind::CubicOut;
    else if (mode == "cubic-inout")s.kind = EaseKind::CubicInOut;
    else if (mode == "quart-in")   s.kind = EaseKind::QuartIn;
    else if (mode == "quart-out")  s.kind = EaseKind::QuartOut;
    else if (mode == "quart-inout")s.kind = EaseKind::QuartInOut;
    else if (mode == "quint-in")   s.kind = EaseKind::QuintIn;
    else if (mode == "quint-out")  s.kind = EaseKind::QuintOut;
    else if (mode == "quint-inout")s.kind = EaseKind::QuintInOut;
    else if (mode == "expo-in")    s.kind = EaseKind::ExpoIn;
    else if (mode == "expo-out")   s.kind = EaseKind::ExpoOut;
    else if (mode == "expo-inout") s.kind = EaseKind::ExpoInOut;
    else if (mode == "circ-in")    s.kind = EaseKind::CircIn;
    else if (mode == "circ-out")   s.kind = EaseKind::CircOut;
    else if (mode == "circ-inout") s.kind = EaseKind::CircInOut;
    else if (mode == "back-in")    s.kind = EaseKind::BackIn;
    else if (mode == "back-out")   s.kind = EaseKind::BackOut;
    else if (mode == "back-inout") s.kind = EaseKind::BackInOut;
    else if (mode == "elastic-out")s.kind = EaseKind::ElasticOut;
    else if (mode == "bounce-in")  s.kind = EaseKind::BounceIn;
    else if (mode == "bounce-out") s.kind = EaseKind::BounceOut;
    else if (mode == "hann")       s.kind = EaseKind::Hann;
    return s;
}

inline float bounceOut(float t) {
    const float n1 = 7.5625f, d1 = 2.75f;
    if (t < 1.0f / d1) return n1 * t * t;
    if (t < 2.0f / d1) { t -= 1.5f / d1; return n1 * t * t + 0.75f; }
    if (t < 2.5f / d1) { t -= 2.25f / d1; return n1 * t * t + 0.9375f; }
    t -= 2.625f / d1;
    return n1 * t * t + 0.984375f;
}

inline float evalEase(float t, const EaseSpec& e) {
    t = std::clamp(t, 0.0f, 1.0f);
    switch (e.kind) {
        case EaseKind::Linear: return t;
        case EaseKind::Power:
            return e.power > 0.0f ? std::pow(t, e.power) : 1.0f - std::pow(1.0f - t, std::fabs(e.power));
        case EaseKind::SineIn:    return 1.0f - std::cos((t * kPi) * 0.5f);
        case EaseKind::SineOut:   return std::sin((t * kPi) * 0.5f);
        case EaseKind::SineInOut: return -(std::cos(kPi * t) - 1.0f) * 0.5f;
        case EaseKind::QuadIn:    return t * t;
        case EaseKind::QuadOut:   { const float u = 1.0f - t; return 1.0f - u * u; }
        case EaseKind::QuadInOut: { const float u = -2.0f * t + 2.0f; return t < 0.5f ? 2.0f * t * t : 1.0f - u * u * 0.5f; }
        case EaseKind::CubicIn:   return t * t * t;
        case EaseKind::CubicOut:  { const float u = 1.0f - t; return 1.0f - u * u * u; }
        case EaseKind::CubicInOut:{ const float u = -2.0f * t + 2.0f; return t < 0.5f ? 4.0f * t * t * t : 1.0f - u * u * u * 0.5f; }
        case EaseKind::QuartIn:   { const float t2 = t * t; return t2 * t2; }
        case EaseKind::QuartOut:  { const float u = 1.0f - t, u2 = u * u; return 1.0f - u2 * u2; }
        case EaseKind::QuartInOut:{ const float t2 = t * t, u = -2.0f * t + 2.0f, u2 = u * u; return t < 0.5f ? 8.0f * t2 * t2 : 1.0f - u2 * u2 * 0.5f; }
        case EaseKind::QuintIn:   return std::pow(t, 5.0f);
        case EaseKind::QuintOut:  return 1.0f - std::pow(1.0f - t, 5.0f);
        case EaseKind::QuintInOut:return t < 0.5f ? 16.0f * std::pow(t, 5.0f) : 1.0f - std::pow(-2.0f * t + 2.0f, 5.0f) * 0.5f;
        case EaseKind::ExpoIn:    return t == 0.0f ? 0.0f : std::pow(2.0f, 10.0f * t - 10.0f);
        case EaseKind::ExpoOut:   return t == 1.0f ? 1.0f : 1.0f - std::pow(2.0f, -10.0f * t);
        case EaseKind::ExpoInOut:
            if (t == 0.0f || t == 1.0f) return t;
            return t < 0.5f ? std::pow(2.0f, 20.0f * t - 10.0f) * 0.5f
                            : (2.0f - std::pow(2.0f, -20.0f * t + 10.0f)) * 0.5f;
        case EaseKind::CircIn:    return 1.0f - std::sqrt(std::max(0.0f, 1.0f - t * t));
        case EaseKind::CircOut:   { const float u = t - 1.0f; return std::sqrt(std::max(0.0f, 1.0f - u * u)); }
        case EaseKind::CircInOut:
            if (t < 0.5f) { const float u = 2.0f * t; return (1.0f - std::sqrt(std::max(0.0f, 1.0f - u * u))) * 0.5f; }
            else { const float u = -2.0f * t + 2.0f; return (std::sqrt(std::max(0.0f, 1.0f - u * u)) + 1.0f) * 0.5f; }
        case EaseKind::BackIn: {
            const float c1 = (e.p1 != 0.0f) ? e.p1 : 1.70158f;
            return (c1 + 1.0f) * t * t * t - c1 * t * t;
        }
        case EaseKind::BackOut: {
            const float c1 = (e.p1 != 0.0f) ? e.p1 : 1.70158f, u = t - 1.0f;
            return 1.0f + (c1 + 1.0f) * u * u * u + c1 * u * u;
        }
        case EaseKind::BackInOut: {
            const float c1 = (e.p1 != 0.0f) ? e.p1 : 1.70158f, c2 = c1 * 1.525f;
            if (t < 0.5f) { const float u = 2.0f * t; return (u * u * ((c2 + 1.0f) * u - c2)) * 0.5f; }
            const float u = 2.0f * t - 2.0f;
            return (u * u * ((c2 + 1.0f) * u + c2) + 2.0f) * 0.5f;
        }
        case EaseKind::ElasticOut: {
            if (t == 0.0f || t == 1.0f) return t;
            const float a = (e.p1 >= 1.0f) ? e.p1 : 1.0f;
            const float p = (e.p2 > 0.0f) ? e.p2 : 0.3f;
            const float s = p / (2.0f * kPi) * std::asin(1.0f / a);
            return a * std::pow(2.0f, -10.0f * t) * std::sin((t - s) * (2.0f * kPi) / p) + 1.0f;
        }
        case EaseKind::BounceOut: return bounceOut(t);
        case EaseKind::BounceIn:  return 1.0f - bounceOut(1.0f - t);
        case EaseKind::Hann:      return 0.5f * (1.0f - std::cos(kPi * t));
    }
    return t;
}

}  // namespace amb
}  // namespace gramsci
