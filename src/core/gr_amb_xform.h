/**
 * @file gr_amb_xform.h
 * @brief Ambisonics sound field tools shared by gr.spat.amb.rot~, fx~, mic~ and conv~ (ACN channels, orders 0..8)
 *
 * - Fit: least squares fit of a direction mapping on the spherical harmonics. Any map e -> g(e) (rotation, zoom,
 *   squeeze) with a direction dependent gain p(e) becomes the matrix T that sends the code of a plane wave
 *   Y(e) to p(e) Y(g(e)); for a rotation T is the exact block diagonal rotation matrix of the harmonics.
 * - Ramp, Mixer: linear parameter ramps and a time varying matrix applied block by block with a crossfade.
 * - Format tables (ambiX, N3D, MaxN, FuMa) and the order weights (max-rE, in-phase).
 * - Small helpers for messages (atoms to text, presets) used by the four objects.
 */

#pragma once

#include "m_pd.h"
#include "gr_amb.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace gramsci {
namespace amb {

// ============================================================================
// Mathematics
// ============================================================================

inline double legendreP(int l, double x) {
    if (l <= 0) return 1.0;
    double p0 = 1.0, p1 = x;
    for (int k = 2; k <= l; ++k) {
        const double p2 = ((2.0 * k - 1.0) * x * p1 - (k - 1.0) * p0) / k;
        p0 = p1;
        p1 = p2;
    }
    return p1;
}

// Gauss-Legendre nodes and weights on [-1, 1]
inline void gaussLegendre(int n, std::vector<double>& x, std::vector<double>& w) {
    x.assign(static_cast<size_t>(n), 0.0);
    w.assign(static_cast<size_t>(n), 0.0);
    const double pi = 3.14159265358979323846;
    for (int i = 0; i < (n + 1) / 2; ++i) {
        double z = std::cos(pi * (i + 0.75) / (n + 0.5)), pp = 1.0;
        for (int it = 0; it < 100; ++it) {
            double p1 = 1.0, p2 = 0.0;
            for (int j = 0; j < n; ++j) {
                const double p3 = p2;
                p2 = p1;
                p1 = ((2.0 * j + 1.0) * z * p2 - j * p3) / (j + 1.0);
            }
            pp = n * (z * p1 - p2) / (z * z - 1.0);
            const double z1 = z;
            z = z1 - p1 / pp;
            if (std::fabs(z - z1) < 1e-14) break;
        }
        x[static_cast<size_t>(i)] = -z;
        x[static_cast<size_t>(n - 1 - i)] = z;
        w[static_cast<size_t>(i)] = w[static_cast<size_t>(n - 1 - i)] = 2.0 / ((1.0 - z * z) * pp * pp);
    }
}

// In-place inverse of an n x n matrix (Gauss-Jordan, partial pivoting); false when singular
inline bool invertMatrix(std::vector<double>& a, int n) {
    std::vector<double> inv(static_cast<size_t>(n) * n, 0.0);
    for (int i = 0; i < n; ++i) inv[static_cast<size_t>(i) * n + i] = 1.0;
    for (int c = 0; c < n; ++c) {
        int piv = c;
        for (int r = c + 1; r < n; ++r)
            if (std::fabs(a[static_cast<size_t>(r) * n + c]) > std::fabs(a[static_cast<size_t>(piv) * n + c])) piv = r;
        if (std::fabs(a[static_cast<size_t>(piv) * n + c]) < 1e-12) return false;
        if (piv != c) {
            for (int k = 0; k < n; ++k) {
                std::swap(a[static_cast<size_t>(piv) * n + k], a[static_cast<size_t>(c) * n + k]);
                std::swap(inv[static_cast<size_t>(piv) * n + k], inv[static_cast<size_t>(c) * n + k]);
            }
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

using Vec3 = std::array<double, 3>;

inline Vec3 dirFromAngles(double azDeg, double elDeg) {
    const double az = azDeg * 0.017453292519943295, el = elDeg * 0.017453292519943295;
    return {std::cos(el) * std::cos(az), std::cos(el) * std::sin(az), std::sin(el)};
}

inline void anglesFromDir(const Vec3& v, double& azDeg, double& elDeg) {
    azDeg = std::atan2(v[1], v[0]) * 57.29577951308232;
    elDeg = std::asin(std::clamp(v[2], -1.0, 1.0)) * 57.29577951308232;
}

using Mat3 = std::array<double, 9>;

// Rotation of the scene: roll about +X first, then pitch about +Y (positive raises the front), then yaw about +Z
// (counterclockwise seen from above, so a source at azimuth 0 goes to azimuth +yaw)
inline Mat3 rotationMatrix(double yawDeg, double pitchDeg, double rollDeg) {
    const double d = 0.017453292519943295;
    const double cy = std::cos(yawDeg * d), sy = std::sin(yawDeg * d);
    const double cp = std::cos(-pitchDeg * d), sp = std::sin(-pitchDeg * d);
    const double cr = std::cos(rollDeg * d), sr = std::sin(rollDeg * d);
    const Mat3 rz = {cy, -sy, 0, sy, cy, 0, 0, 0, 1};
    const Mat3 ry = {cp, 0, sp, 0, 1, 0, -sp, 0, cp};
    const Mat3 rx = {1, 0, 0, 0, cr, -sr, 0, sr, cr};
    auto mul = [](const Mat3& a, const Mat3& b) {
        Mat3 c{};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                for (int k = 0; k < 3; ++k) c[static_cast<size_t>(i * 3 + j)] += a[static_cast<size_t>(i * 3 + k)] * b[static_cast<size_t>(k * 3 + j)];
        return c;
    };
    return mul(rz, mul(ry, rx));
}

inline Mat3 transpose(const Mat3& m) {
    return {m[0], m[3], m[6], m[1], m[4], m[7], m[2], m[5], m[8]};
}

inline Vec3 apply(const Mat3& m, const Vec3& v) {
    return {m[0] * v[0] + m[1] * v[1] + m[2] * v[2], m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
            m[6] * v[0] + m[7] * v[1] + m[8] * v[2]};
}

// ============================================================================
// Least squares fit of a direction mapping
// ============================================================================

struct Fit {
    int order = -1, n = 0, K = 0;
    std::vector<float> dir;       // K unit vectors, 3 floats each
    std::vector<double> G;        // K x n: pseudo-inverse of the harmonics on the points

    bool init(int ord) {
        ord = std::clamp(ord, 0, kMaxOrder);
        if (ord == order) return true;
        order = ord;
        n = channelsForOrder(ord);
        K = std::max(4 * n, 32);
        dir.assign(static_cast<size_t>(3 * K), 0.0f);
        const double golden = 2.399963229728653;    // golden angle in radians
        for (int k = 0; k < K; ++k) {
            const double z = 1.0 - (2.0 * k + 1.0) / K;
            const double r = std::sqrt(std::max(0.0, 1.0 - z * z));
            dir[static_cast<size_t>(3 * k)] = static_cast<float>(r * std::cos(golden * k));
            dir[static_cast<size_t>(3 * k + 1)] = static_cast<float>(r * std::sin(golden * k));
            dir[static_cast<size_t>(3 * k + 2)] = static_cast<float>(z);
        }
        std::vector<double> Y(static_cast<size_t>(n) * K);
        float tmp[kMaxChannels];
        for (int k = 0; k < K; ++k) {
            evalSN3D(ord, dir[static_cast<size_t>(3 * k)], dir[static_cast<size_t>(3 * k + 1)], dir[static_cast<size_t>(3 * k + 2)], tmp);
            for (int j = 0; j < n; ++j) Y[static_cast<size_t>(j) * K + k] = tmp[j];
        }
        std::vector<double> A(static_cast<size_t>(n) * n, 0.0);
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) {
                double s = 0.0;
                for (int k = 0; k < K; ++k) s += Y[static_cast<size_t>(i) * K + k] * Y[static_cast<size_t>(j) * K + k];
                A[static_cast<size_t>(i) * n + j] = s;
            }
        if (!invertMatrix(A, n)) return false;
        G.assign(static_cast<size_t>(K) * n, 0.0);
        for (int k = 0; k < K; ++k)
            for (int j = 0; j < n; ++j) {
                double s = 0.0;
                for (int i = 0; i < n; ++i) s += Y[static_cast<size_t>(i) * K + k] * A[static_cast<size_t>(i) * n + j];
                G[static_cast<size_t>(k) * n + j] = s;
            }
        return true;
    }

    // Matrix (row major, out x in) of the map e -> g(e) with gain p: M = sum_k p_k Y(g(e_k)) G_k.
    // `mapper(e, out, gain)` fills out (unit vector) and gain; with blockdiag only entries of the same degree are kept.
    template <class F>
    void build(F mapper, bool blockdiag, std::vector<float>& M) const {
        std::vector<double> acc(static_cast<size_t>(n) * n, 0.0);
        float y[kMaxChannels];
        for (int k = 0; k < K; ++k) {
            Vec3 e = {dir[static_cast<size_t>(3 * k)], dir[static_cast<size_t>(3 * k + 1)], dir[static_cast<size_t>(3 * k + 2)]};
            Vec3 o = e;
            double g = 1.0;
            mapper(e, o, g);
            const double len = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
            if (len > 0.0) { o[0] /= len; o[1] /= len; o[2] /= len; }
            evalSN3D(order, static_cast<float>(o[0]), static_cast<float>(o[1]), static_cast<float>(o[2]), y);
            const double* Gk = &G[static_cast<size_t>(k) * n];
            for (int i = 0; i < n; ++i) {
                const double yi = g * y[i];
                int lo = 0, hi = n;
                if (blockdiag) {
                    const int l = isqrtInt(i);
                    lo = l * l;
                    hi = (l + 1) * (l + 1);
                }
                double* row = &acc[static_cast<size_t>(i) * n];
                for (int j = lo; j < hi; ++j) row[j] += yi * Gk[j];
            }
        }
        M.assign(static_cast<size_t>(n) * n, 0.0f);
        for (size_t i = 0; i < M.size(); ++i) M[i] = static_cast<float>(acc[i]);
    }
};

// Parity of mirroring the harmonic of channel `acn` about the plane normal to `axis` (0 = x front/back, 1 = y
// left/right, 2 = z up/down): the harmonic changes sign when this is true
inline bool mirrorParity(int acn, int axis) {
    int l = 0, m = 0;
    acnToLM(acn, l, m);
    const int am = std::abs(m);
    if (axis == 1) return m < 0;
    if (axis == 2) return ((l + am) & 1) != 0;
    return ((am & 1) != 0) != (m < 0);
}

// ============================================================================
// Parameter ramps and the time varying matrix
// ============================================================================

struct Ramp {
    double cur = 0.0, target = 0.0, step = 0.0;
    long left = 0;

    void set(double v) { cur = target = v; step = 0.0; left = 0; }
    void to(double v, double ms, double sr) {
        const long n = static_cast<long>(ms * 0.001 * sr);
        if (n <= 0) { set(v); return; }
        target = v;
        left = n;
        step = (v - cur) / static_cast<double>(n);
    }
    bool active() const { return left > 0; }
    double at(long n) const { return left <= 0 ? cur : (n >= left ? target : cur + step * static_cast<double>(n)); }
    void advance(long n) {
        if (left <= 0) return;
        if (n >= left) { cur = target; left = 0; }
        else { cur += step * static_cast<double>(n); left -= n; }
    }
};

class Mixer {
public:
    int n = 0;

    void setup(int order, bool blockdiag) {
        n = channelsForOrder(order);
        lo_.assign(static_cast<size_t>(n), 0);
        hi_.assign(static_cast<size_t>(n), n);
        if (blockdiag) {
            for (int i = 0; i < n; ++i) {
                const int l = isqrtInt(i);
                lo_[static_cast<size_t>(i)] = l * l;
                hi_[static_cast<size_t>(i)] = (l + 1) * (l + 1);
            }
        }
        A_.assign(static_cast<size_t>(n) * n, 0.0f);
        for (int i = 0; i < n; ++i) A_[static_cast<size_t>(i) * n + i] = 1.0f;
        B_ = A_;
        pos_ = len_ = 0;
        yA_.assign(static_cast<size_t>(n) * 2048, 0.0f);
    }

    // Sets the matrix at once (len <= 0) or fades from the current one over `len` samples
    void retarget(const std::vector<float>& M, long len) {
        if (len > 0 && len_ > 0) {
            const float t = static_cast<float>(pos_) / static_cast<float>(len_);
            for (size_t i = 0; i < A_.size(); ++i) A_[i] += (B_[i] - A_[i]) * t;
        } else if (len_ > 0) {
            A_ = B_;
        }
        if (len <= 0) {
            A_ = M;
            B_ = M;
            len_ = pos_ = 0;
        } else {
            B_ = M;
            len_ = len;
            pos_ = 0;
        }
    }

    bool fading() const { return len_ > 0; }

    // `in` and `out` hold n channels of ns samples each (channel c at c * ns); they may not overlap
    void process(const float* in, float* out, int ns) {
        if (static_cast<size_t>(n) * ns > yA_.size()) yA_.assign(static_cast<size_t>(n) * ns, 0.0f);
        if (len_ <= 0) {
            multiply(A_, in, out, ns);
            return;
        }
        float* yA = yA_.data();
        multiply(A_, in, yA, ns);
        multiply(B_, in, out, ns);
        for (int i = 0; i < n; ++i) {
            const float* a = yA + static_cast<size_t>(i) * ns;
            float* o = out + static_cast<size_t>(i) * ns;
            for (int s = 0; s < ns; ++s) {
                const float t = std::min(1.0f, static_cast<float>(pos_ + s + 1) / static_cast<float>(len_));
                o[s] = a[s] + (o[s] - a[s]) * t;
            }
        }
        pos_ += ns;
        if (pos_ >= len_) {
            A_ = B_;
            len_ = pos_ = 0;
        }
    }

private:
    std::vector<float> A_, B_, yA_;
    std::vector<int> lo_, hi_;
    long pos_ = 0, len_ = 0;

    void multiply(const std::vector<float>& M, const float* in, float* out, int ns) const {
        for (int i = 0; i < n; ++i) {
            float* o = out + static_cast<size_t>(i) * ns;
            std::memset(o, 0, static_cast<size_t>(ns) * sizeof(float));
            const float* row = &M[static_cast<size_t>(i) * n];
            for (int j = lo_[static_cast<size_t>(i)]; j < hi_[static_cast<size_t>(i)]; ++j) {
                const float a = row[j];
                if (a == 0.0f) continue;
                const float* x = in + static_cast<size_t>(j) * ns;
                for (int s = 0; s < ns; ++s) o[s] += a * x[s];
            }
        }
    }
};

// ============================================================================
// Formats and order weights
// ============================================================================

enum class Fmt { AmbiX = 0, N3D = 1, MaxN = 2, FuMa = 3 };

inline const char* fmtName(Fmt f) {
    switch (f) {
        case Fmt::N3D:  return "n3d";
        case Fmt::MaxN: return "maxn";
        case Fmt::FuMa: return "fuma";
        default:        return "ambix";
    }
}

inline bool parseFmt(const std::string& s, Fmt& out) {
    if (s == "ambix" || s == "sn3d" || s == "acn" || s == "acn-sn3d") { out = Fmt::AmbiX; return true; }
    if (s == "n3d" || s == "acn-n3d") { out = Fmt::N3D; return true; }
    if (s == "maxn" || s == "acn-maxn") { out = Fmt::MaxN; return true; }
    if (s == "fuma" || s == "furse-malham" || s == "b-format") { out = Fmt::FuMa; return true; }
    return false;
}

inline int fmtMaxOrder(Fmt f) { return f == Fmt::FuMa ? 3 : kMaxOrder; }

// FuMa order W X Y Z R S T U V K L M N O P Q, as ACN indices
inline constexpr int kFuMaToAcn[16] = {0, 3, 1, 2, 6, 7, 5, 8, 4, 12, 13, 11, 14, 10, 15, 9};

inline int fmtChannelToAcn(Fmt f, int j) {
    if (f == Fmt::FuMa) return j >= 0 && j < 16 ? kFuMaToAcn[j] : -1;
    return j;
}

inline int fmtAcnToChannel(Fmt f, int acn) {
    if (f != Fmt::FuMa) return acn;
    for (int j = 0; j < 16; ++j)
        if (kFuMaToAcn[j] == acn) return j;
    return -1;
}

// Multiplier from the SN3D value of channel `acn` to the value in format `f`
inline float fmtFromSN3D(Fmt f, int acn) {
    if (f == Fmt::N3D) return tables().sn3d_to_n3d[acn];
    if (f == Fmt::MaxN || f == Fmt::FuMa) return kSN3DToMaxN[acn];
    return 1.0f;
}

enum class OrderWeights { None = 0, MaxRE, InPhase };

inline bool parseWeights(const std::string& s, OrderWeights& out) {
    if (s == "none" || s == "basic" || s == "off" || s == "0") { out = OrderWeights::None; return true; }
    if (s == "maxre" || s == "maxrE" || s == "max-re") { out = OrderWeights::MaxRE; return true; }
    if (s == "inphase" || s == "inPhase" || s == "in-phase") { out = OrderWeights::InPhase; return true; }
    return false;
}

inline const char* weightsName(OrderWeights w) {
    return w == OrderWeights::MaxRE ? "maxre" : (w == OrderWeights::InPhase ? "inphase" : "none");
}

// Gain of degree l for a field truncated at order N (1 for l = 0)
inline double orderWeight(OrderWeights w, int N, int l) {
    if (w == OrderWeights::None || N <= 0) return 1.0;
    if (w == OrderWeights::MaxRE) {
        const double r = std::cos(137.9 * 0.017453292519943295 / (N + 1.51));
        return legendreP(l, r);
    }
    double g = 1.0;      // N! (N+1)! / ((N+l+1)! (N-l)!)
    for (int k = 0; k < l; ++k) g *= static_cast<double>(N - k) / static_cast<double>(N + 2 + k);
    return g;
}

// ============================================================================
// Messages
// ============================================================================

inline std::string atomText(const t_atom& a) {
    if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%g", static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a))));
    return buf;
}

inline bool isKey(const t_atom& a) { return a.a_type == A_SYMBOL && a.a_w.w_symbol->s_name[0] == '@'; }

inline bool isNum(int argc, const t_atom* argv, int i) { return i < argc && argv[i].a_type == A_FLOAT; }

inline float num(const t_atom* argv, int i) { return atom_getfloat(const_cast<t_atom*>(&argv[i])); }

struct Msg {
    std::string sel;
    std::vector<t_atom> args;
    Msg(const char* s) : sel(s) {}
    Msg& f(float v) { t_atom a; SETFLOAT(&a, v); args.push_back(a); return *this; }
    Msg& s(const std::string& v) { t_atom a; SETSYMBOL(&a, gensym(v.c_str())); args.push_back(a); return *this; }
};

// gr-preset protocol (see gr.preset): "key", "get" (every setting as a message) and "set" (one message back)
template <class Build, class Apply>
void presetMessage(t_symbol* presetName, int argc, t_atom* argv, Build build, Apply apply) {
    if (argc < 2 || argv[0].a_type != A_SYMBOL || argv[1].a_type != A_SYMBOL) return;
    const std::string what = atom_getsymbol(&argv[0])->s_name;
    t_symbol* receiver = atom_getsymbol(&argv[1]);
    if (what == "key") {
        if (!presetName || !receiver->s_thing) return;
        t_atom a[2];
        SETSYMBOL(&a[0], presetName);
        SETFLOAT(&a[1], 0);
        pd_typedmess(receiver->s_thing, gensym("key"), 2, a);
    } else if (what == "get") {
        std::vector<Msg> msgs;
        build(msgs);
        for (const Msg& m : msgs) {
            std::vector<t_atom> a;
            t_atom sel;
            SETSYMBOL(&sel, gensym(m.sel.c_str()));
            a.push_back(sel);
            a.insert(a.end(), m.args.begin(), m.args.end());
            if (receiver->s_thing) pd_typedmess(receiver->s_thing, gensym("data"), static_cast<int>(a.size()), a.data());
        }
    } else if (what == "set") {
        apply(atom_getsymbol(&argv[1]), argc - 2, argv + 2);
    }
}

}  // namespace amb
}  // namespace gramsci
