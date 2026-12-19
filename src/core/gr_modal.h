#pragma once

/**
 * @file gr_modal.h
 * @brief Vibration modes of a flat body of any shape: clamped membrane, or thin plate with a free,
 *        supported or clamped edge. No Pd dependency.
 *
 * The shape is rasterised on a square grid, scaled so that its longest side is 1. The membrane
 * uses the five-point Laplacian. The plate minimises the discrete bending energy, so a free edge
 * comes out as a natural boundary condition. The lowest modes of the resulting sparse, banded
 * eigenproblem are found with a block Krylov method on the inverse (banded Cholesky).
 *
 * Frequencies of a body of size L metres:
 *   membrane  f = c sqrt(lambda) / (2 pi L)         c = wave speed
 *   plate     f = kappa sqrt(lambda) / (2 pi L^2)   kappa = thickness sqrt(E / 12 rho (1 - nu^2))
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

namespace gramsci::modal {

enum class Model { Membrane = 0, Plate = 1 };
enum class Edge { Clamped = 0, Supported = 1, Free = 2 };

struct Point {
    double x, y;
};

// The raster of a shape: nx by ny square cells of side h; the longest side of the grid is 1
struct Mask {
    int nx = 0, ny = 0;
    double h = 0.0;
    std::vector<uint8_t> cell;
    bool at(int i, int j) const { return i >= 0 && j >= 0 && i < nx && j < ny && cell[static_cast<size_t>(i * ny + j)]; }
    int count() const {
        int n = 0;
        for (auto c : cell) n += c;
        return n;
    }
};

// inside(u, v) with u, v in 0..1 over the bounding box; width and height give its proportions
inline Mask makeMask(double width, double height, int resolution, const std::function<bool(double, double)>& inside) {
    Mask m;
    const double longest = std::max(width, height);
    m.h = 1.0 / resolution;
    m.nx = std::max(4, static_cast<int>(std::lround(resolution * width / longest)));
    m.ny = std::max(4, static_cast<int>(std::lround(resolution * height / longest)));
    m.cell.assign(static_cast<size_t>(m.nx * m.ny), 0);
    for (int i = 0; i < m.nx; ++i)
        for (int j = 0; j < m.ny; ++j)
            m.cell[static_cast<size_t>(i * m.ny + j)] = inside((i + 0.5) / m.nx, (j + 0.5) / m.ny) ? 1 : 0;
    return m;
}

inline bool insidePolygon(const std::vector<Point>& p, double x, double y) {
    bool in = false;
    for (size_t i = 0, j = p.size() - 1; i < p.size(); j = i++) {
        if (((p[i].y > y) != (p[j].y > y)) && (x < (p[j].x - p[i].x) * (y - p[i].y) / (p[j].y - p[i].y) + p[i].x))
            in = !in;
    }
    return in;
}

struct ModeSet {
    std::vector<double> lambda;    // sqrt(eigenvalue) of each mode, ascending
    std::vector<float> shape;      // modes x vertices, normalised so the mean square over the body is 1
    int nx = 0, ny = 0;            // cells; the vertices are (nx + 1) x (ny + 1)
    std::vector<uint8_t> body;     // 1 for vertices that belong to the body
    Model model = Model::Plate;

    int modes() const { return static_cast<int>(lambda.size()); }
    int vertices() const { return (nx + 1) * (ny + 1); }

    // Value of every mode at (u, v), 0..1 over the bounding box (bilinear)
    void sample(double u, double v, std::vector<float>& out) const {
        const int M = modes();
        out.assign(static_cast<size_t>(M), 0.0f);
        if (!M) return;
        const double x = std::clamp(u, 0.0, 1.0) * nx, y = std::clamp(v, 0.0, 1.0) * ny;
        const int i = std::min(static_cast<int>(x), nx - 1), j = std::min(static_cast<int>(y), ny - 1);
        const double fx = x - i, fy = y - j;
        const int V = vertices();
        const int idx[4] = {i * (ny + 1) + j, (i + 1) * (ny + 1) + j, i * (ny + 1) + j + 1, (i + 1) * (ny + 1) + j + 1};
        const double w[4] = {(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
        for (int k = 0; k < M; ++k) {
            const float* s = shape.data() + static_cast<size_t>(k) * static_cast<size_t>(V);
            double a = 0.0;
            for (int c = 0; c < 4; ++c) a += w[c] * s[idx[c]];
            out[static_cast<size_t>(k)] = static_cast<float>(a);
        }
    }
};

namespace detail {

// Symmetric banded matrix, lower part: at(i, d) is the element (i, i - d)
struct Banded {
    int n = 0, w = 0;
    std::vector<double> a;
    void init(int size, int band) {
        n = size;
        w = band;
        a.assign(static_cast<size_t>(n) * static_cast<size_t>(w + 1), 0.0);
    }
    double& at(int i, int d) { return a[static_cast<size_t>(i) * static_cast<size_t>(w + 1) + static_cast<size_t>(d)]; }
    double get(int i, int d) const { return a[static_cast<size_t>(i) * static_cast<size_t>(w + 1) + static_cast<size_t>(d)]; }
    void add(int i, int j, double v) {
        if (i >= j && i - j <= w) at(i, i - j) += v;
    }
    bool cholesky() {
        for (int i = 0; i < n; ++i) {
            const int j0 = std::max(0, i - w);
            for (int j = j0; j <= i; ++j) {
                double s = at(i, i - j);
                for (int k = std::max(j0, j - w); k < j; ++k) s -= at(i, i - k) * at(j, j - k);
                if (i == j) {
                    if (!(s > 0.0)) return false;
                    at(i, 0) = std::sqrt(s);
                } else {
                    at(i, i - j) = s / at(j, 0);
                }
            }
        }
        return true;
    }
    void solve(double* x) const {
        for (int i = 0; i < n; ++i) {
            double s = x[i];
            for (int k = std::max(0, i - w); k < i; ++k) s -= get(i, i - k) * x[k];
            x[i] = s / get(i, 0);
        }
        for (int i = n - 1; i >= 0; --i) {
            double s = x[i];
            for (int k = i + 1; k <= std::min(n - 1, i + w); ++k) s -= get(k, k - i) * x[k];
            x[i] = s / get(i, 0);
        }
    }
};

// Eigen-decomposition of a dense symmetric matrix (Householder + QL, after JAMA).
// V holds the matrix on input and the eigenvectors (columns) on output; d the eigenvalues, ascending.
inline void symmetricEigen(std::vector<double>& V, int n, std::vector<double>& d) {
    std::vector<double> e(static_cast<size_t>(n), 0.0);
    d.assign(static_cast<size_t>(n), 0.0);
    auto v = [&](int i, int j) -> double& { return V[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(j)]; };
    for (int j = 0; j < n; ++j) d[j] = v(n - 1, j);
    for (int i = n - 1; i > 0; --i) {
        double scale = 0.0, h = 0.0;
        for (int k = 0; k < i; ++k) scale += std::fabs(d[k]);
        if (scale == 0.0) {
            e[i] = d[i - 1];
            for (int j = 0; j < i; ++j) {
                d[j] = v(i - 1, j);
                v(i, j) = 0.0;
                v(j, i) = 0.0;
            }
        } else {
            for (int k = 0; k < i; ++k) {
                d[k] /= scale;
                h += d[k] * d[k];
            }
            double f = d[i - 1];
            double g = f > 0 ? -std::sqrt(h) : std::sqrt(h);
            e[i] = scale * g;
            h -= f * g;
            d[i - 1] = f - g;
            for (int j = 0; j < i; ++j) e[j] = 0.0;
            for (int j = 0; j < i; ++j) {
                f = d[j];
                v(j, i) = f;
                g = e[j] + v(j, j) * f;
                for (int k = j + 1; k <= i - 1; ++k) {
                    g += v(k, j) * d[k];
                    e[k] += v(k, j) * f;
                }
                e[j] = g;
            }
            f = 0.0;
            for (int j = 0; j < i; ++j) {
                e[j] /= h;
                f += e[j] * d[j];
            }
            const double hh = f / (h + h);
            for (int j = 0; j < i; ++j) e[j] -= hh * d[j];
            for (int j = 0; j < i; ++j) {
                f = d[j];
                g = e[j];
                for (int k = j; k <= i - 1; ++k) v(k, j) -= (f * e[k] + g * d[k]);
                d[j] = v(i - 1, j);
                v(i, j) = 0.0;
            }
        }
        d[i] = h;
    }
    for (int i = 0; i < n - 1; ++i) {
        v(n - 1, i) = v(i, i);
        v(i, i) = 1.0;
        const double h = d[i + 1];
        if (h != 0.0) {
            for (int k = 0; k <= i; ++k) d[k] = v(k, i + 1) / h;
            for (int j = 0; j <= i; ++j) {
                double g = 0.0;
                for (int k = 0; k <= i; ++k) g += v(k, i + 1) * v(k, j);
                for (int k = 0; k <= i; ++k) v(k, j) -= g * d[k];
            }
        }
        for (int k = 0; k <= i; ++k) v(k, i + 1) = 0.0;
    }
    for (int j = 0; j < n; ++j) {
        d[j] = v(n - 1, j);
        v(n - 1, j) = 0.0;
    }
    v(n - 1, n - 1) = 1.0;
    e[0] = 0.0;

    for (int i = 1; i < n; ++i) e[i - 1] = e[i];
    e[n - 1] = 0.0;
    double f = 0.0, tst1 = 0.0;
    const double eps = std::pow(2.0, -52.0);
    for (int l = 0; l < n; ++l) {
        tst1 = std::max(tst1, std::fabs(d[l]) + std::fabs(e[l]));
        int m = l;
        while (m < n - 1) {
            if (std::fabs(e[m]) <= eps * tst1) break;
            ++m;
        }
        if (m > l) {
            int iter = 0;
            do {
                double g = d[l];
                double p = (d[l + 1] - g) / (2.0 * e[l]);
                double r = std::hypot(p, 1.0);
                if (p < 0) r = -r;
                d[l] = e[l] / (p + r);
                d[l + 1] = e[l] * (p + r);
                const double dl1 = d[l + 1];
                double h = g - d[l];
                for (int i = l + 2; i < n; ++i) d[i] -= h;
                f += h;
                p = d[m];
                double c = 1.0, c2 = c, c3 = c;
                const double el1 = e[l + 1];
                double s = 0.0, s2 = 0.0;
                for (int i = m - 1; i >= l; --i) {
                    c3 = c2;
                    c2 = c;
                    s2 = s;
                    g = c * e[i];
                    h = c * p;
                    r = std::hypot(p, e[i]);
                    e[i + 1] = s * r;
                    s = e[i] / r;
                    c = p / r;
                    p = c * d[i] - s * g;
                    d[i + 1] = h + s * (c * g + s * d[i]);
                    for (int k = 0; k < n; ++k) {
                        h = v(k, i + 1);
                        v(k, i + 1) = s * v(k, i) + c * h;
                        v(k, i) = c * v(k, i) - s * h;
                    }
                }
                p = -s * s2 * c3 * el1 * e[l] / dl1;
                e[l] = s * p;
                d[l] = c * p;
            } while (std::fabs(e[l]) > eps * tst1 && ++iter < 60);
        }
        d[l] = d[l] + f;
        e[l] = 0.0;
    }
    for (int i = 0; i < n - 1; ++i) {
        int k = i;
        double p = d[i];
        for (int j = i + 1; j < n; ++j)
            if (d[j] < p) {
                k = j;
                p = d[j];
            }
        if (k != i) {
            d[k] = d[i];
            d[i] = p;
            for (int j = 0; j < n; ++j) std::swap(v(j, i), v(j, k));
        }
    }
}

// one row of a difference operator: up to four vertices and their weights
struct Stencil {
    int n = 0;
    int id[4];
    double c[4];
    void add(int vertex, double weight) {
        if (vertex < 0) return;      // a vertex held at zero
        id[n] = vertex;
        c[n] = weight;
        ++n;
    }
};

inline void addProduct(Banded& K, const Stencil& a, const Stencil& b, double w) {
    for (int i = 0; i < a.n; ++i)
        for (int j = 0; j < b.n; ++j) K.add(a.id[i], b.id[j], w * a.c[i] * b.c[j]);
}

}  // namespace detail

// Computes up to `want` modes. Returns an empty set when the shape is too small to vibrate.
inline ModeSet solve(const Mask& mask, Model model, Edge edge, double nu, int want) {
    using detail::Stencil;
    ModeSet out;
    out.model = model;
    out.nx = mask.nx;
    out.ny = mask.ny;
    const int VX = mask.nx + 1, VY = mask.ny + 1;
    const double h = mask.h;

    std::vector<int> around(static_cast<size_t>(VX * VY), 0);   // cells of the body touching each vertex
    for (int i = 0; i < VX; ++i)
        for (int j = 0; j < VY; ++j)
            around[i * VY + j] = mask.at(i - 1, j - 1) + mask.at(i, j - 1) + mask.at(i - 1, j) + mask.at(i, j);

    const bool fixedEdge = model == Model::Membrane || edge != Edge::Free;
    std::vector<int> id(static_cast<size_t>(VX * VY), -1);
    std::vector<double> mass;
    out.body.assign(static_cast<size_t>(VX * VY), 0);
    int N = 0;
    for (int i = 0; i < VX; ++i) {
        for (int j = 0; j < VY; ++j) {
            const int a = around[i * VY + j];
            if (!a) continue;
            out.body[i * VY + j] = 1;
            if (fixedEdge && a < 4) continue;
            id[i * VY + j] = N++;
            mass.push_back(a / 4.0 * h * h);
        }
    }
    if (N < 4) return out;

    auto vid = [&](int i, int j) { return (i < 0 || j < 0 || i >= VX || j >= VY) ? -1 : id[i * VY + j]; };
    const int band = (model == Model::Membrane ? 1 : 2) * VY + 2;
    detail::Banded K;
    K.init(N, std::min(band, N - 1));

    if (model == Model::Membrane) {
        for (int i = 0; i < VX; ++i) {
            for (int j = 0; j < VY; ++j) {
                const int a = vid(i, j);
                if (a < 0) continue;
                K.add(a, a, 4.0);          // (times h^-2, and the mass is h^2)
                for (const auto& d : {std::pair<int, int>{-1, 0}, {0, -1}, {1, 0}, {0, 1}}) {
                    const int b = vid(i + d.first, j + d.second);
                    if (b >= 0) K.add(a, b, -1.0);
                }
            }
        }
    } else {
        const double ih2 = 1.0 / (h * h);
        auto edgeX = [&](int i, int j) { return mask.at(i, j) || mask.at(i, j - 1); };   // (i,j)-(i+1,j)
        auto edgeY = [&](int i, int j) { return mask.at(i, j) || mask.at(i - 1, j); };
        for (int i = 0; i < VX; ++i) {
            for (int j = 0; j < VY; ++j) {
                const int a = around[i * VY + j];
                if (!a) continue;
                const double area = a / 4.0 * h * h;
                const bool left = edgeX(i - 1, j), right = edgeX(i, j), down = edgeY(i, j - 1), up = edgeY(i, j);
                const bool hasX = left && right, hasY = down && up;
                Stencil xx, yy;
                if (hasX) {
                    xx.add(vid(i - 1, j), ih2);
                    xx.add(vid(i, j), -2.0 * ih2);
                    xx.add(vid(i + 1, j), ih2);
                }
                if (hasY) {
                    yy.add(vid(i, j - 1), ih2);
                    yy.add(vid(i, j), -2.0 * ih2);
                    yy.add(vid(i, j + 1), ih2);
                }
                if (hasX && hasY) {
                    detail::addProduct(K, xx, xx, area);
                    detail::addProduct(K, yy, yy, area);
                    detail::addProduct(K, xx, yy, area * nu);
                    detail::addProduct(K, yy, xx, area * nu);
                } else if (hasX) {      // on a straight edge only the tangential curvature is free
                    detail::addProduct(K, xx, xx, area * (1.0 - nu * nu));
                } else if (hasY) {
                    detail::addProduct(K, yy, yy, area * (1.0 - nu * nu));
                }
                if (edge == Edge::Clamped && a < 4) {
                    // zero slope: mirror the inner neighbour across the edge
                    if (left != right) {
                        Stencil s;
                        s.add(vid(left ? i - 1 : i + 1, j), 2.0 * ih2);
                        detail::addProduct(K, s, s, area);
                    }
                    if (down != up) {
                        Stencil s;
                        s.add(vid(i, down ? j - 1 : j + 1), 2.0 * ih2);
                        detail::addProduct(K, s, s, area);
                    }
                }
            }
        }
        for (int i = 0; i < mask.nx; ++i) {
            for (int j = 0; j < mask.ny; ++j) {
                if (!mask.at(i, j)) continue;
                Stencil s;
                s.add(vid(i, j), ih2);
                s.add(vid(i + 1, j), -ih2);
                s.add(vid(i, j + 1), -ih2);
                s.add(vid(i + 1, j + 1), ih2);
                detail::addProduct(K, s, s, 2.0 * (1.0 - nu) * h * h);
            }
        }
    }

    // symmetric standard form S = M^-1/2 K M^-1/2, shifted so that rigid motions stay positive
    std::vector<double> sm(static_cast<size_t>(N));
    for (int i = 0; i < N; ++i) sm[i] = 1.0 / std::sqrt(mass[i]);
    for (int i = 0; i < N; ++i)
        for (int d = 0; d <= std::min(i, K.w); ++d) K.at(i, d) *= sm[i] * sm[i - d];
    const double shift = model == Model::Membrane ? 1.0 : 20.0;
    for (int i = 0; i < N; ++i) K.at(i, 0) += shift;
    if (!K.cholesky()) return out;

    const bool rigid = model == Model::Plate && edge != Edge::Clamped;
    const int extra = rigid ? 6 : 0;
    const int need = std::min(std::max(1, want) + extra, N);
    const int block = std::min(6, N);
    const int dim = std::min(N, (static_cast<int>(need * 1.8) + 36) / block * block);

    // block Krylov basis of the inverse, fully re-orthogonalised
    std::vector<std::vector<double>> Q, AQ;
    Q.reserve(dim);
    AQ.reserve(dim);
    uint32_t seed = 12345u;
    auto random = [&] {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return static_cast<double>(seed) / 4294967296.0 - 0.5;
    };
    auto dot = [&](const std::vector<double>& a, const std::vector<double>& b) {
        double s = 0.0;
        for (int i = 0; i < N; ++i) s += a[i] * b[i];
        return s;
    };
    auto push = [&](std::vector<double> v) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            const double before = std::sqrt(dot(v, v));
            for (int pass = 0; pass < 2; ++pass)
                for (const auto& q : Q) {
                    const double p = dot(v, q);
                    for (int i = 0; i < N; ++i) v[i] -= p * q[i];
                }
            const double after = std::sqrt(dot(v, v));
            if (after > 1e-8 * before && after > 0.0) {
                for (auto& x : v) x /= after;
                Q.push_back(v);
                AQ.push_back(v);
                K.solve(AQ.back().data());
                return;
            }
            for (auto& x : v) x = random();
        }
    };
    for (int b = 0; b < block && static_cast<int>(Q.size()) < dim; ++b) {
        std::vector<double> v(static_cast<size_t>(N));
        for (auto& x : v) x = random();
        push(v);
    }
    for (size_t next = 0; static_cast<int>(Q.size()) < dim && next < Q.size(); ++next) push(AQ[next]);

    const int m = static_cast<int>(Q.size());
    std::vector<double> T(static_cast<size_t>(m) * m, 0.0), ev;
    for (int i = 0; i < m; ++i)
        for (int j = 0; j <= i; ++j) T[i * m + j] = T[j * m + i] = 0.5 * (dot(Q[i], AQ[j]) + dot(Q[j], AQ[i]));
    detail::symmetricEigen(T, m, ev);

    // the largest eigenvalues of the inverse are the lowest modes
    const int V = VX * VY;
    double area = 0.0;
    for (double w : mass) area += w;
    std::vector<double> u(static_cast<size_t>(N));
    for (int r = 0; r < m && static_cast<int>(out.lambda.size()) < want; ++r) {
        const int col = m - 1 - r;
        if (!(ev[col] > 0.0)) break;
        const double lam = 1.0 / ev[col] - shift;
        if (rigid && lam < 0.5) continue;          // rigid-body motion, no sound
        std::fill(u.begin(), u.end(), 0.0);
        for (int k = 0; k < m; ++k) {
            const double c = T[k * m + col];
            for (int i = 0; i < N; ++i) u[i] += c * Q[k][i];
        }
        out.lambda.push_back(std::sqrt(std::max(0.0, lam)));
        const size_t base = out.shape.size();
        out.shape.resize(base + V, 0.0f);
        const double norm = std::sqrt(area);
        for (int p = 0; p < V; ++p)
            if (id[p] >= 0) out.shape[base + p] = static_cast<float>(u[id[p]] * sm[id[p]] * norm);
    }
    return out;
}

}  // namespace gramsci::modal
