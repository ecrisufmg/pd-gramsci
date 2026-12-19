/**
 * @file gr_physsim.h
 * @brief Rigid-sphere physics for gr.spat.phys: bodies in an enclosure, forces, collisions and impact events.
 *
 * Pure C++ (no Pd). World frame as in gr_spk.h: x to the right, y to the front, z up; the listener is the origin.
 *
 * - Enclosure: none, sphere (radius R) or box (half sizes hx hy hz). Box faces: 0 front (+y), 1 back (-y),
 *   2 left (-x), 3 right (+x), 4 floor (-z), 5 ceiling (+z). The sphere is face 0.
 * - Forces: mutual gravity (G, softening; O(N^2), real time up to a few hundred bodies), uniform gravity vector, central spring (acceleration -k p), drag.
 * - Flow field: sources set from outside (a point and a velocity each) push every body near them along their velocity,
 *   force = field_gain * v * exp(-(d / field_radius)^2), divided by the mass of the body.
 * - Planar: with `planar` every body stays on the horizontal plane z = 0 (2D spatialization).
 * - Integration: velocity Verlet with fixed substeps; collisions are resolved after each substep with a normal
 *   impulse (restitution), Coulomb-like tangential loss on walls and positional correction (no sticking).
 * - Every impact faster than min_vel (and than the speed a resting contact gains in one substep) becomes an Event, stamped with its time inside the step, so the caller can
 *   schedule it at the exact logical time.
 */
#ifndef GR_PHYSSIM_H
#define GR_PHYSSIM_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace gramsci {
namespace physsim {

constexpr int kMaxBodies = 1024;
constexpr int kBoxFaces = 6;

struct Vec3 {
    double x = 0.0, y = 0.0, z = 0.0;
    Vec3() = default;
    Vec3(double a, double b, double c) : x(a), y(b), z(c) {}
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(double s) const { return {x * s, y * s, z * s}; }
    Vec3& operator+=(const Vec3& o) { x += o.x; y += o.y; z += o.z; return *this; }
    Vec3& operator-=(const Vec3& o) { x -= o.x; y -= o.y; z -= o.z; return *this; }
    Vec3& operator*=(double s) { x *= s; y *= s; z *= s; return *this; }
    double dot(const Vec3& o) const { return x * o.x + y * o.y + z * o.z; }
    double norm2() const { return dot(*this); }
    double norm() const { return std::sqrt(norm2()); }
};

enum class Shape { None, Sphere, Box };

struct Body {
    Vec3 p, v, a;
    double m = 1.0, r = 0.05;
    bool active = true;
    bool fixed = false;
    double invMass() const { return (fixed || !(m > 0.0)) ? 0.0 : 1.0 / m; }
};

struct Params {
    Shape shape = Shape::Sphere;
    double radius = 1.0;                         // sphere
    Vec3 half{1.0, 1.0, 1.0};                    // box half sizes
    double G = 0.0, softening = 0.05;            // mutual gravity
    Vec3 gravity{0.0, 0.0, 0.0};                 // uniform field
    double spring = 0.0;                         // central spring: a = -k p
    double drag = 0.0;                           // velocity decay per second: v *= exp(-drag dt)
    double restitution = 0.9;                    // body-body
    double wall_restitution = 0.9;               // body-wall
    double wall_friction = 0.0;                  // fraction of tangential speed lost in a wall impact (0..1)
    bool collide = true;                         // body-body collisions
    double min_vel = 0.02;                       // impacts slower than this are resolved silently
    bool planar = false;                         // keep z = 0 (bodies move on the horizontal plane)
    double field_gain = 1.0;                     // flow field strength
    double field_radius = 0.5;                   // flow field reach (gaussian width)
};

// one source of the flow field: it pushes the bodies near p along v
struct FieldSource {
    Vec3 p, v;
};

enum class EventKind { Hit, Wall };

struct Event {
    EventKind kind = EventKind::Hit;
    int i = 0, j = 0;                            // bodies (Hit) or body and face (Wall)
    double vel = 0.0;                            // normal approach speed, >= 0
    double mass = 0.0;                           // reduced mass (Hit) or body mass (Wall); 0 = immovable
    Vec3 point;                                  // contact point, world frame
    double t = 0.0;                              // seconds since the start of the step
};

class World {
public:
    Params prm;
    std::vector<Body> bodies;
    std::vector<FieldSource> field;

    int count() const { return static_cast<int>(bodies.size()); }

    void resize(int n) {
        n = std::clamp(n, 0, kMaxBodies);
        bodies.resize(static_cast<size_t>(n));
    }

    // advance dt seconds in `substeps` equal steps; impacts are appended to `events`
    void step(double dt, int substeps, std::vector<Event>& events) {
        if (!(dt > 0.0) || bodies.empty()) return;
        substeps = std::clamp(substeps, 1, 64);
        const double h = dt / substeps;
        computeAccel();
        for (int s = 0; s < substeps; ++s) {
            const double t_end = (s + 1) * h;
            for (auto& b : bodies) {
                if (!b.active || b.fixed) continue;
                b.v += b.a * (0.5 * h);
                b.p += b.v * h;
            }
            computeAccel();
            const double decay = prm.drag > 0.0 ? std::exp(-prm.drag * h) : 1.0;
            for (auto& b : bodies) {
                if (!b.active || b.fixed) continue;
                b.v += b.a * (0.5 * h);
                if (decay != 1.0) b.v *= decay;
            }
            if (prm.collide) collideBodies(t_end, h, events);
            collideWalls(t_end, h, events);
            if (prm.planar) flatten();
        }
    }

    // move every body onto the plane z = 0 and drop its vertical speed
    void flatten() {
        for (auto& b : bodies) {
            b.p.z = 0.0;
            b.v.z = 0.0;
        }
    }

    // keep every body inside the enclosure (after edits from outside)
    void confine() {
        for (auto& b : bodies) {
            Vec3 n;
            double pen;
            int face;
            if (deepestWall(b, n, pen, face)) b.p -= n * pen;
        }
        if (prm.planar) flatten();
    }

    double kinetic() const {
        double e = 0.0;
        for (const auto& b : bodies)
            if (b.active && !b.fixed) e += 0.5 * b.m * b.v.norm2();
        return e;
    }

    double potential() const {
        double e = 0.0;
        const int n = count();
        for (int i = 0; i < n; ++i) {
            const Body& bi = bodies[static_cast<size_t>(i)];
            if (!bi.active) continue;
            if (!bi.fixed) {
                e -= bi.m * prm.gravity.dot(bi.p);
                e += 0.5 * bi.m * prm.spring * bi.p.norm2();
            }
            if (prm.G == 0.0) continue;
            for (int j = i + 1; j < n; ++j) {
                const Body& bj = bodies[static_cast<size_t>(j)];
                if (!bj.active) continue;
                const double d2 = (bj.p - bi.p).norm2() + prm.softening * prm.softening;
                e -= prm.G * bi.m * bj.m / std::sqrt(d2);
            }
        }
        return e;
    }

    double energy() const { return kinetic() + potential(); }

    // classic figure-eight three-body orbit (Chenciner & Montgomery), scaled to `size` (G = 1, m = 1 at size 1)
    void figureEight(double size) {
        resize(3);
        const double s = size > 0.0 ? size : 1.0;
        const double vs = 1.0 / std::sqrt(s);     // keeps the orbit with G = 1, m = 1 at any size
        const Vec3 p1{0.97000436, -0.24308753, 0.0}, v3{-0.93240737, -0.86473146, 0.0};
        bodies[0].p = p1 * s;
        bodies[1].p = p1 * -s;
        bodies[2].p = Vec3{};
        bodies[0].v = v3 * (-0.5 * vs);
        bodies[1].v = v3 * (-0.5 * vs);
        bodies[2].v = v3 * vs;
        for (auto& b : bodies) {
            b.m = 1.0;
            b.active = true;
            b.fixed = false;
        }
        prm.G = 1.0;
    }

private:
    std::vector<int> order_;

    void computeAccel() {
        const int n = count();
        for (auto& b : bodies) {
            b.a = prm.gravity;
            if (prm.spring != 0.0) b.a -= b.p * prm.spring;
        }
        if (!field.empty() && prm.field_gain != 0.0 && prm.field_radius > 0.0) {
            const double inv_r2 = 1.0 / (prm.field_radius * prm.field_radius);
            for (auto& b : bodies) {
                if (!b.active || b.fixed) continue;
                Vec3 f;
                for (const auto& s : field) {
                    const double d2 = (b.p - s.p).norm2() * inv_r2;
                    if (d2 < 16.0) f += s.v * std::exp(-d2);
                }
                b.a += f * (prm.field_gain * b.invMass());
            }
        }
        if (prm.planar)
            for (auto& b : bodies) b.a.z = 0.0;
        if (prm.G == 0.0) return;
        const double eps2 = prm.softening * prm.softening;
        for (int i = 0; i < n; ++i) {
            Body& bi = bodies[static_cast<size_t>(i)];
            if (!bi.active) continue;
            for (int j = i + 1; j < n; ++j) {
                Body& bj = bodies[static_cast<size_t>(j)];
                if (!bj.active) continue;
                const Vec3 d = bj.p - bi.p;
                const double r2 = d.norm2() + eps2;
                const double inv = prm.G / (r2 * std::sqrt(r2));
                bi.a += d * (inv * bj.m);
                bj.a -= d * (inv * bi.m);
            }
        }
    }

    // sweep and prune on x, then normal impulse + positional correction
    void collideBodies(double t, double h, std::vector<Event>& events) {
        const int n = count();
        order_.clear();
        for (int i = 0; i < n; ++i)
            if (bodies[static_cast<size_t>(i)].active) order_.push_back(i);
        std::sort(order_.begin(), order_.end(), [this](int a, int b) {
            const Body& A = bodies[static_cast<size_t>(a)];
            const Body& B = bodies[static_cast<size_t>(b)];
            return A.p.x - A.r < B.p.x - B.r;
        });
        const size_t m = order_.size();
        for (size_t u = 0; u < m; ++u) {
            const int i = order_[u];
            Body& A = bodies[static_cast<size_t>(i)];
            const double right = A.p.x + A.r;
            for (size_t w = u + 1; w < m; ++w) {
                const int j = order_[w];
                Body& B = bodies[static_cast<size_t>(j)];
                if (B.p.x - B.r > right) break;
                resolvePair(i, j, A, B, t, h, events);
            }
        }
    }

    // how long before the end of the substep the contact began: the depth reached at the approach speed
    static double contactBack(double h, double pen, double speed) {
        return speed > 1e-12 ? std::min(h * (1.0 - 1e-9), pen / speed) : 0.0;
    }

    // below this approach speed a contact is resting, not an impact: it does not bounce (that would feed energy
    // back through the positional correction and chatter forever) and makes no event
    double restingSpeed(const Vec3& rel_a, const Vec3& n, double h) const {
        return std::max(prm.min_vel, 4.0 * std::fabs(rel_a.dot(n)) * h);
    }

    void resolvePair(int i, int j, Body& A, Body& B, double t, double h, std::vector<Event>& events) {
        const double wa = A.invMass(), wb = B.invMass();
        if (wa + wb == 0.0) return;                         // two fixed bodies
        const Vec3 d = B.p - A.p;
        const double rr = A.r + B.r;
        const double d2 = d.norm2();
        if (d2 >= rr * rr) return;
        const double dist = std::sqrt(d2);
        const Vec3 nrm = dist > 1e-12 ? d * (1.0 / dist) : Vec3{1.0, 0.0, 0.0};
        // separate
        const double pen = rr - dist;
        const double vn0 = (B.v - A.v).dot(nrm);
        const double back = contactBack(h, pen, -vn0);
        A.p -= nrm * (pen * wa / (wa + wb));
        B.p += nrm * (pen * wb / (wa + wb));
        // impulse
        const double vn = (B.v - A.v).dot(nrm);             // < 0: approaching
        if (vn >= 0.0) return;
        const bool resting = -vn < restingSpeed(B.a - A.a, nrm, h);
        const double jimp = -(1.0 + (resting ? 0.0 : prm.restitution)) * vn / (wa + wb);
        A.v -= nrm * (jimp * wa);
        B.v += nrm * (jimp * wb);
        if (resting) return;
        Event e;
        e.kind = EventKind::Hit;
        e.i = std::min(i, j);
        e.j = std::max(i, j);
        e.vel = std::max(0.0, -vn - (A.a - B.a).dot(nrm) * back);   // the speed when the contact began
        e.mass = 1.0 / (wa + wb);
        if (wa == 0.0 || wb == 0.0) e.mass = wa == 0.0 ? B.m : A.m;
        e.point = A.p + nrm * A.r;
        e.t = t - back;
        events.push_back(e);
    }

    // the wall the body overlaps most: outward normal, penetration depth and face index
    bool deepestWall(const Body& b, Vec3& n, double& pen, int& face) const {
        pen = 0.0;
        if (prm.shape == Shape::Sphere) {
            const double lim = std::max(0.0, prm.radius - b.r);
            const double d = b.p.norm();
            if (d <= lim) return false;
            n = d > 1e-12 ? b.p * (1.0 / d) : Vec3{0.0, 1.0, 0.0};
            pen = d - lim;
            face = 0;
            return true;
        }
        if (prm.shape == Shape::Box) {
            const double hx = std::max(0.0, prm.half.x - b.r);
            const double hy = std::max(0.0, prm.half.y - b.r);
            const double hz = std::max(0.0, prm.half.z - b.r);
            const struct { double over; int face; Vec3 n; } c[kBoxFaces] = {
                {b.p.y - hy, 0, {0, 1, 0}},  {-b.p.y - hy, 1, {0, -1, 0}},
                {-b.p.x - hx, 2, {-1, 0, 0}}, {b.p.x - hx, 3, {1, 0, 0}},
                {-b.p.z - hz, 4, {0, 0, -1}}, {b.p.z - hz, 5, {0, 0, 1}},
            };
            for (const auto& k : c) {
                if (k.over > pen) {
                    pen = k.over;
                    n = k.n;
                    face = k.face;
                }
            }
            return pen > 0.0;
        }
        return false;
    }

    void collideWalls(double t, double h, std::vector<Event>& events) {
        if (prm.shape == Shape::None) return;
        const int n = count();
        for (int i = 0; i < n; ++i) {
            Body& b = bodies[static_cast<size_t>(i)];
            if (!b.active || b.fixed) continue;
            // a box corner can touch up to three faces in one substep
            for (int pass = 0; pass < 3; ++pass) {
                Vec3 nrm;
                double pen;
                int face = 0;
                if (!deepestWall(b, nrm, pen, face)) break;
                b.p -= nrm * pen;
                const double vn = b.v.dot(nrm);                 // > 0: moving into the wall
                const double back = contactBack(h, pen, vn);
                if (vn <= 0.0) continue;
                const Vec3 vt = b.v - nrm * vn;
                const bool resting = vn < restingSpeed(b.a, nrm, h);
                if (resting) {
                    b.v = vt;                                  // slides along the wall, no bounce, no event
                    continue;
                }
                b.v = vt * (1.0 - std::clamp(prm.wall_friction, 0.0, 1.0)) - nrm * (vn * prm.wall_restitution);
                Event e;
                e.kind = EventKind::Wall;
                e.i = i;
                e.j = face;
                e.vel = std::max(0.0, vn - b.a.dot(nrm) * back);   // the speed when the contact began
                e.mass = b.m;
                e.point = b.p + nrm * b.r;
                e.t = t - back;
                events.push_back(e);
            }
        }
    }
};

}  // namespace physsim
}  // namespace gramsci

#endif  // GR_PHYSSIM_H
