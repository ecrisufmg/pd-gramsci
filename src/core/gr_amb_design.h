/**
 * @file gr_amb_design.h
 * @brief Loudspeaker decoder design for gr.amb.dec~: order weights, AllRAD, sampling and virtual microphone
 *        decoders. Runs on the control thread; everything is in double precision.
 *
 * Convention: a design matrix has one row per real loudspeaker and one column per ACN channel, and expects an
 * input in N3D normalization.
 *
 * AllRAD follows F. Zotter and M. Frank, "All-Round Ambisonic Panning and Decoding", JAES 60(10), 2012: an ideal
 * sampling decoder to a dense set of virtual loudspeakers, which are panned to the real ones with VBAP over the
 * triangulated convex hull. Holes of the layout are closed with imaginary loudspeakers whose signal is shared,
 * with constant energy, by their neighbours.
 */

#pragma once

#include "gr_amb.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <string>
#include <vector>

namespace gramsci {
namespace amb {

constexpr int kMaxSpeakers = 128;
constexpr double kPiD = 3.14159265358979323846;

// ---------------------------------------------------------------- order weights

enum class Weights { Basic = 0, MaxRE = 1, InPhase = 2 };

inline const char* weightsName(Weights w) {
    switch (w) {
        case Weights::MaxRE:   return "maxre";
        case Weights::InPhase: return "inphase";
        default:               return "basic";
    }
}

inline bool parseWeights(std::string s, Weights& out) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (s == "basic" || s == "none") out = Weights::Basic;
    else if (s == "maxre") out = Weights::MaxRE;
    else if (s == "inphase") out = Weights::InPhase;
    else return false;
    return true;
}

// Legendre polynomial P_n(x) and its derivative (|x| < 1)
inline void legendre(int n, double x, double& p, double& dp) {
    double p0 = 1.0, p1 = x;
    if (n == 0) { p = 1.0; dp = 0.0; return; }
    for (int l = 2; l <= n; ++l) {
        const double p2 = ((2 * l - 1) * x * p1 - (l - 1) * p0) / l;
        p0 = p1;
        p1 = p2;
    }
    p = p1;
    dp = n * (x * p1 - p0) / (x * x - 1.0);
}

// Gain of each degree l = 0..order. With `compensate`, the gains are scaled so that the energy of a diffuse
// field is the same as with no weighting.
inline std::vector<double> orderWeights(Weights kind, int order, bool compensate) {
    std::vector<double> w(static_cast<size_t>(order + 1), 1.0);
    if (kind == Weights::MaxRE && order > 0) {
        // w_l = P_l(r_E), r_E being the largest root of P_{order+1}
        double x = std::cos(2.4068 / (order + 1.51));
        for (int i = 0; i < 50; ++i) {
            double p = 0.0, dp = 0.0;
            legendre(order + 1, x, p, dp);
            const double step = p / dp;
            x -= step;
            if (std::fabs(step) < 1e-15) break;
        }
        for (int l = 1; l <= order; ++l) {
            double dp = 0.0;
            legendre(l, x, w[static_cast<size_t>(l)], dp);
        }
    } else if (kind == Weights::InPhase) {
        // w_l = N! (N+1)! / ((N-l)! (N+l+1)!)
        for (int l = 1; l <= order; ++l) {
            w[static_cast<size_t>(l)] = w[static_cast<size_t>(l - 1)] * (order - l + 1.0) / (order + l + 1.0);
        }
    }
    if (compensate && kind != Weights::Basic) {
        double sum = 0.0;
        for (int l = 0; l <= order; ++l) sum += (2 * l + 1) * w[static_cast<size_t>(l)] * w[static_cast<size_t>(l)];
        const double c = (order + 1) / std::sqrt(sum);
        for (double& v : w) v *= c;
    }
    return w;
}

// ---------------------------------------------------------------- geometry

struct Vec3 {
    double x = 0.0, y = 0.0, z = 0.0;
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(double s) const { return {x * s, y * s, z * s}; }
};

inline double dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline double norm(const Vec3& a) { return std::sqrt(dot(a, a)); }
inline Vec3 normalized(const Vec3& a) {
    const double n = norm(a);
    return n > 1e-12 ? a * (1.0 / n) : Vec3{1.0, 0.0, 0.0};
}

inline Vec3 direction(double azDeg, double elDeg) {
    const double az = azDeg * kPiD / 180.0, el = elDeg * kPiD / 180.0;
    return {std::cos(el) * std::cos(az), std::cos(el) * std::sin(az), std::sin(el)};
}

inline void directionAngles(const Vec3& v, double& azDeg, double& elDeg) {
    azDeg = std::atan2(v.y, v.x) * 180.0 / kPiD;
    elDeg = std::asin(std::clamp(v.z, -1.0, 1.0)) * 180.0 / kPiD;
    if (std::fabs(azDeg) < 1e-9) azDeg = 0.0;
    if (std::fabs(elDeg) < 1e-9) elDeg = 0.0;
}

// Spherical harmonics of order 8 (81 values) in double precision storage
inline std::array<double, kMaxChannels> harmonics(const Vec3& v, bool n3d) {
    float sh[kMaxChannels];
    evalSN3D(kMaxOrder, static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z), sh);
    std::array<double, kMaxChannels> out{};
    for (int c = 0; c < kMaxChannels; ++c) {
        out[static_cast<size_t>(c)] = n3d ? static_cast<double>(sh[c]) * std::sqrt(2.0 * isqrtInt(c) + 1.0)
                                          : static_cast<double>(sh[c]);
    }
    return out;
}

// ---------------------------------------------------------------- matrices and speakers

struct Matrix {
    int rows = 0;
    int cols = 0;
    std::vector<double> v;

    Matrix() = default;
    Matrix(int r, int c) : rows(r), cols(c), v(static_cast<size_t>(r) * static_cast<size_t>(c), 0.0) {}
    double& at(int r, int c) { return v[static_cast<size_t>(r * cols + c)]; }
    double at(int r, int c) const { return v[static_cast<size_t>(r * cols + c)]; }
};

struct Speaker {
    double az = 0.0;            // degrees, 0 = front, +90 = left
    double el = 0.0;            // degrees, +90 = up
    int channel = 0;            // output channel (real speakers)
    bool imaginary = false;
    double gain = 1.0;          // imaginary speakers: share of their signal kept by the neighbours (0..1)
};

// ---------------------------------------------------------------- convex hull and triangulation

struct Face {
    std::vector<int> vertices;
    Vec3 normal;                // outward
    double distance = 0.0;      // of the plane to the origin; negative: the origin is outside the hull
};

// Brute force hull of points on the unit sphere, with coplanar points gathered in one polygonal face
inline std::vector<Face> hullFaces(const std::vector<Vec3>& p) {
    constexpr double eps = 1e-3;
    const int n = static_cast<int>(p.size());
    std::vector<Face> faces;
    auto contains = [](const std::vector<int>& big, const std::vector<int>& small) {
        return std::includes(big.begin(), big.end(), small.begin(), small.end());
    };
    for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
            for (int k = j + 1; k < n; ++k) {
                Vec3 nv = cross(p[static_cast<size_t>(j)] - p[static_cast<size_t>(i)],
                                p[static_cast<size_t>(k)] - p[static_cast<size_t>(i)]);
                const double len = norm(nv);
                if (len < 1e-6) continue;
                nv = nv * (1.0 / len);
                double d = dot(nv, p[static_cast<size_t>(i)]);
                // already part of a known face?
                const std::vector<int> triple{i, j, k};
                bool known = false;
                for (const Face& f : faces) {
                    if (contains(f.vertices, triple)) { known = true; break; }
                }
                if (known) continue;
                double lo = 0.0, hi = 0.0;
                for (int q = 0; q < n && (hi <= eps || lo >= -eps); ++q) {
                    const double s = dot(nv, p[static_cast<size_t>(q)]) - d;
                    lo = std::min(lo, s);
                    hi = std::max(hi, s);
                }
                if (hi > eps) {
                    if (lo < -eps) continue;
                    nv = nv * -1.0;
                    d = -d;
                } else if (lo >= -eps && d < 0.0) {     // every point on the plane: point it away from the origin
                    nv = nv * -1.0;
                    d = -d;
                }
                Face f;
                f.normal = nv;
                f.distance = d;
                for (int q = 0; q < n; ++q) {
                    if (std::fabs(dot(nv, p[static_cast<size_t>(q)]) - d) <= eps) f.vertices.push_back(q);
                }
                faces.erase(std::remove_if(faces.begin(), faces.end(),
                                           [&](const Face& old) { return contains(f.vertices, old.vertices); }),
                            faces.end());
                faces.push_back(std::move(f));
            }
        }
    }
    return faces;
}

// Adds imaginary speakers until the origin lies well inside the hull of all directions
inline void closeHoles(std::vector<Speaker>& all, double imagGain) {
    constexpr double minDistance = 0.15;        // no hull face wider than a cap of about 81 degrees of radius
    const Vec3 axes[6] = {{0, 0, 1}, {0, 0, -1}, {-1, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
    auto nearExisting = [&](const Vec3& v, double degrees) {
        const double limit = std::cos(degrees * kPiD / 180.0);
        for (const Speaker& s : all) {
            if (dot(direction(s.az, s.el), v) > limit) return true;
        }
        return false;
    };
    auto add = [&](const Vec3& v) {
        Speaker s;
        directionAngles(v, s.az, s.el);
        s.imaginary = true;
        s.channel = -1;
        s.gain = imagGain;
        all.push_back(s);
    };
    for (int pass = 0; pass < 24; ++pass) {
        std::vector<Vec3> p;
        for (const Speaker& s : all) p.push_back(direction(s.az, s.el));
        const std::vector<Face> faces = hullFaces(p);
        bool flat = faces.empty();
        for (const Face& f : faces) flat = flat || f.vertices.size() == p.size();
        if (flat) {
            bool added = false;
            for (const Vec3& a : axes) {
                if (!nearExisting(a, 10.0)) { add(a); added = true; break; }
            }
            if (!added) return;
            continue;
        }
        const Face* worst = &faces.front();
        for (const Face& f : faces) {
            if (f.distance < worst->distance) worst = &f;
        }
        if (worst->distance >= minDistance) return;
        bool added = false;
        for (const Vec3& a : axes) {            // prefer the axes: predictable and symmetric
            if (nearExisting(a, 45.0)) continue;
            for (const Face& f : faces) {
                if (f.distance < minDistance && dot(f.normal, a) > 0.4) { add(a); added = true; break; }
            }
            if (added) break;
        }
        if (!added) {
            if (nearExisting(worst->normal, 5.0)) return;
            add(worst->normal);
        }
    }
}

struct Triangle {
    std::array<int, 3> v{};
    std::array<Vec3, 3> inv;    // rows of the inverse of [a b c]
};

struct AllRadInfo {
    std::vector<Speaker> imaginary;     // imaginary speakers that were added automatically
    int triangles = 0;
};

// Checks that no two speakers share a direction
inline bool checkSpeakers(const std::vector<Speaker>& speakers, std::string& error) {
    int real = 0;
    for (size_t i = 0; i < speakers.size(); ++i) {
        if (!speakers[i].imaginary) ++real;
        for (size_t j = i + 1; j < speakers.size(); ++j) {
            if (dot(direction(speakers[i].az, speakers[i].el), direction(speakers[j].az, speakers[j].el)) > 0.99985) {
                error = "speakers " + std::to_string(i) + " and " + std::to_string(j) + " share a direction";
                return false;
            }
        }
    }
    if (real < 1) { error = "no loudspeakers"; return false; }
    if (static_cast<int>(speakers.size()) > kMaxSpeakers) {
        error = "too many loudspeakers (maximum " + std::to_string(kMaxSpeakers) + ")";
        return false;
    }
    return true;
}

struct TriangulatedHull {
    int realCount = 0;
    std::vector<int> row;                   // real index per hull vertex, -1 for imaginary
    std::vector<double> keep;               // imaginary speaker gain (0..1), -1 for real
    std::vector<Triangle> triangles;
    std::vector<std::vector<double>> down;  // downmix per vertex onto real speakers
    std::vector<Speaker> autoImaginary;     // imaginary speakers added to close holes
};

// Closes holes, triangulates the convex hull of real + imaginary directions, and computes energy-preserving downmix
inline bool buildTriangulatedHull(const std::vector<Speaker>& speakers, double imagGain, TriangulatedHull& out,
                                  std::string& error) {
    if (!checkSpeakers(speakers, error)) return false;
    out = {};
    std::vector<Speaker> all = speakers;
    closeHoles(all, imagGain);
    out.autoImaginary.assign(all.begin() + static_cast<std::ptrdiff_t>(speakers.size()), all.end());

    std::vector<Vec3> p;
    for (const Speaker& s : all) {
        p.push_back(direction(s.az, s.el));
        out.keep.push_back(s.imaginary ? std::clamp(s.gain, 0.0, 1.0) : -1.0);
    }

    // triangulation; a polygonal face gets an extra imaginary speaker at its middle, which keeps it symmetric
    std::vector<std::array<int, 3>> tri;
    for (const Face& f : hullFaces(p)) {
        if (f.vertices.size() == 3) {
            tri.push_back({f.vertices[0], f.vertices[1], f.vertices[2]});
            continue;
        }
        Vec3 middle{};
        for (int q : f.vertices) middle = middle + p[static_cast<size_t>(q)];
        middle = normalized(middle);
        const Vec3 e1 = normalized(p[static_cast<size_t>(f.vertices[0])] -
                                   middle * dot(p[static_cast<size_t>(f.vertices[0])], middle));
        const Vec3 e2 = cross(middle, e1);
        std::vector<std::pair<double, int>> ring;
        for (int q : f.vertices) {
            const Vec3& v = p[static_cast<size_t>(q)];
            ring.emplace_back(std::atan2(dot(v, e2), dot(v, e1)), q);
        }
        std::sort(ring.begin(), ring.end());
        const int c = static_cast<int>(p.size());
        p.push_back(middle);
        out.keep.push_back(1.0);
        for (size_t i = 0; i < ring.size(); ++i) tri.push_back({c, ring[i].second, ring[(i + 1) % ring.size()].second});
    }

    for (const auto& t : tri) {
        const Vec3 a = p[static_cast<size_t>(t[0])], b = p[static_cast<size_t>(t[1])], c = p[static_cast<size_t>(t[2])];
        const double det = dot(a, cross(b, c));
        if (std::fabs(det) < 1e-7) continue;
        Triangle T;
        T.v = t;
        T.inv = {cross(b, c) * (1.0 / det), cross(c, a) * (1.0 / det), cross(a, b) * (1.0 / det)};
        out.triangles.push_back(T);
    }
    if (out.triangles.empty()) { error = "could not triangulate the loudspeaker layout"; return false; }

    // downmix of each imaginary speaker onto the real ones, through its neighbours
    const int n = static_cast<int>(p.size());
    out.row.assign(static_cast<size_t>(n), -1);
    for (int i = 0; i < n; ++i) {
        if (out.keep[static_cast<size_t>(i)] < 0.0) out.row[static_cast<size_t>(i)] = out.realCount++;
    }
    std::vector<std::vector<int>> neighbours(static_cast<size_t>(n));
    for (const Triangle& t : out.triangles) {
        for (int a = 0; a < 3; ++a) {
            for (int b = 0; b < 3; ++b) {
                auto& list = neighbours[static_cast<size_t>(t.v[static_cast<size_t>(a)])];
                const int q = t.v[static_cast<size_t>(b)];
                if (a != b && std::find(list.begin(), list.end(), q) == list.end()) list.push_back(q);
            }
        }
    }
    out.down.assign(static_cast<size_t>(n), std::vector<double>(static_cast<size_t>(out.realCount), 0.0));
    for (int i = 0; i < n; ++i) {
        if (out.row[static_cast<size_t>(i)] >= 0) out.down[static_cast<size_t>(i)][static_cast<size_t>(out.row[static_cast<size_t>(i)])] = 1.0;
    }
    for (int pass = 0; pass < 32; ++pass) {
        auto next = out.down;
        for (int i = 0; i < n; ++i) {
            if (out.row[static_cast<size_t>(i)] >= 0) continue;
            std::vector<double> sum(static_cast<size_t>(out.realCount), 0.0);
            for (int q : neighbours[static_cast<size_t>(i)]) {
                for (int m = 0; m < out.realCount; ++m) sum[static_cast<size_t>(m)] += out.down[static_cast<size_t>(q)][static_cast<size_t>(m)];
            }
            double e = 0.0;
            for (double s : sum) e += s * s;
            if (e > 0.0) {
                for (double& s : sum) s /= std::sqrt(e);
            }
            next[static_cast<size_t>(i)] = sum;
        }
        out.down.swap(next);
    }
    return true;
}

// AllRAD matrix of order 8 (rows: real speakers, in the order they appear). Columns do not depend on the order,
// so a decoder of order N is made of the first (N+1)^2 of them.
inline bool designAllRad(const std::vector<Speaker>& speakers, double imagGain, Matrix& out, AllRadInfo& info,
                         std::string& error) {
    TriangulatedHull hull;
    if (!buildTriangulatedHull(speakers, imagGain, hull, error)) return false;
    info.imaginary = std::move(hull.autoImaginary);
    info.triangles = static_cast<int>(hull.triangles.size());

    // virtual loudspeakers: a Fibonacci grid mirrored left/right, so that symmetric layouts decode symmetrically
    constexpr int half = 2600;
    std::vector<Vec3> grid;
    grid.reserve(2 * half);
    for (int i = 0; i < half; ++i) {
        const double z = 1.0 - (2.0 * i + 1.0) / half;
        const double r = std::sqrt(1.0 - z * z);
        const double phi = i * kPiD * (3.0 - std::sqrt(5.0));
        grid.push_back({r * std::cos(phi), r * std::sin(phi), z});
        grid.push_back({r * std::cos(phi), -r * std::sin(phi), z});
    }

    const int real = hull.realCount;
    out = Matrix(real, kMaxChannels);
    std::vector<double> g(static_cast<size_t>(real));
    for (const Vec3& u : grid) {
        const Triangle* best = nullptr;
        double bestMin = -1e30;
        std::array<double, 3> bestG{};
        for (const Triangle& t : hull.triangles) {
            const std::array<double, 3> a{dot(t.inv[0], u), dot(t.inv[1], u), dot(t.inv[2], u)};
            const double lowest = std::min({a[0], a[1], a[2]});
            if (lowest > bestMin) {
                bestMin = lowest;
                best = &t;
                bestG = a;
                if (lowest >= 0.0) break;
            }
        }
        double e = 0.0;
        for (double& v : bestG) {
            v = std::max(0.0, v);
            e += v * v;
        }
        if (!(e > 0.0)) continue;
        for (double& v : bestG) v /= std::sqrt(e);

        std::fill(g.begin(), g.end(), 0.0);
        double target = 0.0;                    // energy to keep
        for (int a = 0; a < 3; ++a) {
            const int q = best->v[static_cast<size_t>(a)];
            const double share = hull.row[static_cast<size_t>(q)] >= 0 ? 1.0 : hull.keep[static_cast<size_t>(q)];
            const auto& d = hull.down[static_cast<size_t>(q)];
            double de = 0.0;
            for (int m = 0; m < real; ++m) {
                g[static_cast<size_t>(m)] += bestG[static_cast<size_t>(a)] * share * d[static_cast<size_t>(m)];
                de += d[static_cast<size_t>(m)] * d[static_cast<size_t>(m)];
            }
            const double v = bestG[static_cast<size_t>(a)] * share;
            target += v * v * de;
        }
        double have = 0.0;
        for (double v : g) have += v * v;
        if (!(have > 0.0)) continue;
        const double fix = std::sqrt(target / have) / static_cast<double>(grid.size());
        const auto y = harmonics(u, true);
        for (int m = 0; m < real; ++m) {
            const double gm = g[static_cast<size_t>(m)] * fix;
            if (gm == 0.0) continue;
            for (int c = 0; c < kMaxChannels; ++c) out.at(m, c) += gm * y[static_cast<size_t>(c)];
        }
    }
    return true;
}

// Sampling (projection) decoder: each speaker samples the sound field in its own direction
inline bool designSampling(const std::vector<Speaker>& speakers, Matrix& out, std::string& error) {
    if (!checkSpeakers(speakers, error)) return false;
    std::vector<Vec3> p;
    for (const Speaker& s : speakers) {
        if (!s.imaginary) p.push_back(direction(s.az, s.el));
    }
    out = Matrix(static_cast<int>(p.size()), kMaxChannels);
    for (int m = 0; m < out.rows; ++m) {
        const auto y = harmonics(p[static_cast<size_t>(m)], true);
        for (int c = 0; c < kMaxChannels; ++c) out.at(m, c) = y[static_cast<size_t>(c)] / out.rows;
    }
    return true;
}

// Virtual microphones: one beam per speaker, of polar pattern ((1-p) + p cos(angle))^beamOrder
// (p = 0 omnidirectional, 0.5 cardioid, 1 figure of eight), with unit gain on its axis
inline bool designVirtualMics(const std::vector<Speaker>& speakers, double pattern, int beamOrder, Matrix& out,
                              std::string& error) {
    if (!checkSpeakers(speakers, error)) return false;
    beamOrder = std::clamp(beamOrder, 0, kMaxOrder);
    std::vector<double> a{1.0};                 // Legendre series of the pattern
    for (int i = 0; i < beamOrder; ++i) {
        std::vector<double> next(a.size() + 1, 0.0);
        for (size_t l = 0; l < a.size(); ++l) {
            next[l] += (1.0 - pattern) * a[l];
            next[l + 1] += pattern * a[l] * (l + 1.0) / (2.0 * l + 1.0);
            if (l > 0) next[l - 1] += pattern * a[l] * l / (2.0 * l + 1.0);
        }
        a.swap(next);
    }
    std::vector<Vec3> p;
    for (const Speaker& s : speakers) {
        if (!s.imaginary) p.push_back(direction(s.az, s.el));
    }
    out = Matrix(static_cast<int>(p.size()), kMaxChannels);
    for (int m = 0; m < out.rows; ++m) {
        const auto y = harmonics(p[static_cast<size_t>(m)], false);
        for (int c = 0; c < channelsForOrder(beamOrder); ++c) {
            const int l = isqrtInt(c);
            out.at(m, c) = a[static_cast<size_t>(l)] * y[static_cast<size_t>(c)] / std::sqrt(2.0 * l + 1.0);
        }
    }
    return true;
}

// Largest gain (square root of the summed energy of all speakers) for a plane wave from a speaker direction
inline double peakGainAtSpeakers(const Matrix& m, const std::vector<Speaker>& speakers) {
    double peak = 0.0;
    for (const Speaker& s : speakers) {
        if (s.imaginary) continue;
        const auto y = harmonics(direction(s.az, s.el), true);
        double e = 0.0;
        for (int r = 0; r < m.rows; ++r) {
            double v = 0.0;
            for (int c = 0; c < m.cols; ++c) v += m.at(r, c) * y[static_cast<size_t>(c)];
            e += v * v;
        }
        peak = std::max(peak, std::sqrt(e));
    }
    return peak;
}

}  // namespace amb
}  // namespace gramsci
