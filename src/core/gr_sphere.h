/**
 * @file gr_sphere.h
 * @brief Shared 3D sphere geometry, camera orbit, depth-sorted rendering, built-in speaker layouts and 3D panning
 *        (DBAP / spherical VBAP) for gr.spat.speakers and gr.spat.3d.
 *
 * World coordinates follow gr_plane.h and Ambisonics (ACN):
 *   x to the right, y to the front, z up; radius 1 is the reference unit sphere.
 *   az in (-180, 180] degrees (0 front, +90 left, -90 right), el in [-90, 90] degrees (+90 up).
 */
#ifndef GR_SPHERE_H
#define GR_SPHERE_H

#include "gramsci.hpp"
#include "gr_plane.h"
#include "gr_amb_design.h"
#include "gr_panlaw.h"
#include "gr_spk.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

namespace gramsci {
namespace sphere {

using spk::kPi;
using spk::kDeg;
using spk::kRad;
using spk::kMaxRadius;
constexpr float kPerspDist = 4.6f;

using spk::Vec3f;
using Spk3D = spk::Speaker;
using Src3D = spk::Source;

struct TrailPt {
    float x = 0.0f, y = 0.0f, z = 0.0f;
};

// ------------------------------------------------------------------ coordinates and layouts (gr_spk.h)

using spk::wrap180;
using spk::sphericalToWorld;
using spk::toWorld;
using spk::worldToSpherical;
using spk::speakerRing;
using spk::isAmbDecLayout;
using spk::isNumericLayout;
using spk::layoutByName;

inline std::string angleText(float v) {
    char b[24];
    const float rounded = std::round(v * 10.0f) * 0.1f;
    if (std::abs(rounded) < 0.05f) return "0";
    std::snprintf(b, sizeof b, std::abs(rounded - std::round(rounded)) < 0.05f ? "%.0f" : "%.1f",
                  static_cast<double>(rounded));
    return b;
}

inline const std::vector<const char*>& layoutNames() {
    static const std::vector<const char*> names{
        "stereo", "quad", "5.0", "5.1", "7.0", "7.1", "5.1.4", "7.1.4", "hexagon", "octagon", "cube", "dome", "octahedron"
    };
    return names;
}

// Layout name carried by one atom. Names such as 5.1 or 7 arrive from Pd as numbers.
inline std::string layoutWord(const gramsci::AtomValue& v) { return v.raw; }

// shortest text of a value, to three decimals (the properties fields)
inline std::string compactText(float v) {
    char b[32];
    const double r = std::round(static_cast<double>(v) * 1000.0) / 1000.0;
    std::snprintf(b, sizeof b, "%g", r == 0.0 ? 0.0 : r);
    return b;
}

inline std::vector<Src3D> sourceRing(int n, float el = 0.0f, float r = 0.75f) {
    std::vector<Src3D> v;
    if (n <= 1) {
        v.push_back({0.0f, el, r, 0.0f, "", true});
        return v;
    }
    for (int i = 0; i < n; ++i)
        v.push_back({wrap180(static_cast<float>(i) * (360.0f / static_cast<float>(n))), el, r, 0.0f, "", true});
    return v;
}

// ------------------------------------------------------------------ camera & projection

enum class ViewPreset { View3D = 0, Top = 1, Front = 2, Side = 3 };

struct Proj {
    float sx = 0.0f, sy = 0.0f;
    float camZ = 0.0f;          // eye-aligned coordinate (>0 closer to viewer)
    float persp = 1.0f;
    float depth = 0.5f;         // 0 back .. 1 front within [-extent, extent]
};

struct Camera {
    ViewPreset preset = ViewPreset::View3D;
    float yaw = -24.0f;
    float pitch = 24.0f;
    bool ortho = false;

    void setPreset(ViewPreset p) {
        preset = p;
        switch (p) {
            case ViewPreset::Top:   yaw = 0.0f;   pitch = 90.0f; ortho = true;  break;
            case ViewPreset::Front: yaw = 0.0f;   pitch = 0.0f;  ortho = true;  break;
            case ViewPreset::Side:  yaw = 90.0f;  pitch = 0.0f;  ortho = true;  break;
            default:                yaw = -24.0f; pitch = 24.0f; ortho = false; break;
        }
    }

    void orbitDelta(float dxPx, float dyPx, float yaw0, float pitch0) {
        preset = ViewPreset::View3D;
        ortho = false;
        yaw = wrap180(yaw0 - dxPx * 0.45f);
        pitch = std::clamp(pitch0 + dyPx * 0.45f, -89.9f, 89.9f);
    }

    void basis(Vec3f& right, Vec3f& up, Vec3f& eye) const {
        const float y = yaw * kDeg, p = pitch * kDeg;
        const float cy = std::cos(y), sy = std::sin(y);
        const float cp = std::cos(p), sp = std::sin(p);
        right = {cy, sy, 0.0f};
        eye = {sy * cp, -cy * cp, sp};
        // up = cross(eye, right)
        up = {eye.y * right.z - eye.z * right.y,
              eye.z * right.x - eye.x * right.z,
              eye.x * right.y - eye.y * right.x};
    }

    Proj project(float wx, float wy, float wz, float cx, float cy, float unitR, float extent) const {
        Vec3f right, up, eye;
        basis(right, up, eye);
        const float u = wx * right.x + wy * right.y + wz * right.z;
        const float v = wx * up.x + wy * up.y + wz * up.z;
        const float z = wx * eye.x + wy * eye.y + wz * eye.z;
        const float zn = z / std::max(0.25f, extent);
        const float persp = ortho ? 1.0f : (kPerspDist / std::max(0.6f, kPerspDist - zn));
        const float scale = (unitR / extent) * persp;
        return {cx + u * scale, cy - v * scale, z, persp, std::clamp(0.5f + 0.5f * zn, 0.0f, 1.0f)};
    }

    // Moves a point that starts at (az0, el0, r0) by a mouse offset. Shift changes only the elevation and Alt only
    // the distance. Otherwise the point follows the mouse on its sphere, staying in the hemisphere (as seen from the
    // camera) where the drag began; beyond the silhouette it stays on the rim. With freePlaneInTop, the Top view
    // moves the point horizontally at constant height.
    void dragPoint(float az0, float el0, float r0, float dxPx, float dyPx, float unitR, float extent,
                   bool shift, bool alt, bool freePlaneInTop, float minR, float maxR,
                   float& outAz, float& outEl, float& outR) const {
        outAz = az0;
        outEl = el0;
        outR = r0;
        const float top = std::max(maxR, r0);
        if (shift) {
            outEl = std::clamp(el0 - dyPx * 0.55f, -90.0f, 90.0f);
            return;
        }
        if (alt) {
            outR = std::clamp(r0 - dyPx / std::max(10.0f, unitR / extent), minR, top);
            return;
        }
        if (std::abs(dxPx) < 1e-6f && std::abs(dyPx) < 1e-6f) return;
        const Vec3f p0 = toWorld(az0, el0, r0);
        const Proj pr0 = project(p0.x, p0.y, p0.z, 0.0f, 0.0f, unitR, extent);
        const float scale = std::max(4.0f, (unitR / extent) * pr0.persp);
        const float du = dxPx / scale, dv = -dyPx / scale;
        Vec3f right, up, eye;
        basis(right, up, eye);
        if (preset == ViewPreset::Top && freePlaneInTop) {
            Vec3f q{p0.x + right.x * du + up.x * dv, p0.y + right.y * du + up.y * dv, p0.z};
            const float flat = std::hypot(q.x, q.y);
            const float limit = std::sqrt(std::max(0.0f, top * top - q.z * q.z));
            if (flat > limit && flat > 1e-6f) {
                q.x *= limit / flat;
                q.y *= limit / flat;
            }
            worldToSpherical(q.x, q.y, q.z, outAz, outEl, outR);
            outR = std::clamp(outR, minR, top);
            return;
        }
        if (r0 < 0.02f) {          // at the center there is no sphere: move in the plane of the screen
            Vec3f q{p0.x + right.x * du + up.x * dv, p0.y + right.y * du + up.y * dv,
                    p0.z + right.z * du + up.z * dv};
            worldToSpherical(q.x, q.y, q.z, outAz, outEl, outR);
            outR = std::clamp(outR, minR, top);
            return;
        }
        float u = p0.x * right.x + p0.y * right.y + p0.z * right.z + du;
        float v = p0.x * up.x + p0.y * up.y + p0.z * up.z + dv;
        const float z0 = p0.x * eye.x + p0.y * eye.y + p0.z * eye.z;
        // a point that starts on the rim goes to the front or upper half
        const float side = std::abs(z0) > 1e-3f ? (z0 > 0.0f ? 1.0f : -1.0f) : (eye.y + eye.z >= 0.0f ? 1.0f : -1.0f);
        const float d2 = u * u + v * v;
        float z = 0.0f;
        if (d2 >= r0 * r0) {
            const float k = r0 / std::sqrt(d2);
            u *= k;
            v *= k;
        } else {
            z = side * std::sqrt(r0 * r0 - d2);
        }
        float unused = 0.0f;
        worldToSpherical(right.x * u + up.x * v + eye.x * z, right.y * u + up.y * v + eye.y * z,
                         right.z * u + up.z * v + eye.z * z, outAz, outEl, unused);
    }
};

// ------------------------------------------------------------------ 3D panning laws (gr_panlaw.h)

using panlaw::VbapHull;
using panlaw::rebuildHull;
using panlaw::computeDbap3D;
using panlaw::computeVbap3D;

// ------------------------------------------------------------------ header & view pills

struct ViewChip {
    ViewPreset preset;
    const char* label;
    float x, w;
};

template <class Obj>
std::vector<ViewChip> headerViewChips(Obj& o, float W) {
    static constexpr ViewPreset kP[4] = {ViewPreset::View3D, ViewPreset::Top, ViewPreset::Front, ViewPreset::Side};
    static constexpr const char* kL[4] = {"3D", "Top", "Front", "Side"};
    std::vector<ViewChip> chips;
    float x = W - 22.0f;
    for (int i = 3; i >= 0; --i) {
        const float cw = o.textWidth(kL[i], 7.0f) + 8.0f;
        x -= cw;
        chips.push_back({kP[i], kL[i], x, cw});
        x -= 2.0f;
    }
    std::reverse(chips.begin(), chips.end());
    return chips;
}

template <class Obj>
void drawHeaderWithViews(Obj& o, Graphics& g, const plane::Layout& L, const plane::Style& st, float W,
                         const std::string& title, const std::string& chipText, ViewPreset active,
                         float& outChipX0, float& outChipX1) {
    const float cy = L.headerH * 0.5f;
    g.setColor(st.header);
    g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, L.headerH - (st.expanded ? 0.0f : 2.0f), 5.0f);
    if (st.expanded) {
        g.setColor(st.border.withAlpha(0.5f));
        g.drawLine(1.0f, L.headerH, W - 1.0f, L.headerH, 1.0f);
    }

    const auto chips = headerViewChips(o, W);
    const float rightStart = chips.empty() ? W - 6.0f : chips.front().x - 6.0f;

    outChipX0 = outChipX1 = 0.0f;
    float titleRight = rightStart;
    if (!chipText.empty() && rightStart > 90.0f) {
        const float cw = o.textWidth(chipText, 7.5f) + 10.0f;
        if (cw + 55.0f < rightStart) {
            const float cx = rightStart - cw;
            outChipX0 = cx;
            outChipX1 = cx + cw;
            titleRight = cx - 6.0f;
            g.setColor(st.point.withAlpha(0.18f));
            g.fillRoundedRect(cx, 2.5f, cw, L.headerH - 4.0f, 3.0f);
            g.setColor(st.point.withAlpha(0.65f));
            g.strokeRoundedRect(cx, 2.5f, cw, L.headerH - 4.0f, 3.0f, 0.8f);
            g.setColor(st.text);
            o.drawTextCY(g, chipText, cx + 5.0f, cy, cw, 7.5f);
        }
    }

    std::string t = title;
    while (t.size() > 1 && o.textWidth(t, 8.5f) > titleRight - 10.0f) t.pop_back();
    o.drawObjectName(g, t, 8.0f, cy, 8.5f, st.text, st.header);    // "gr." in the red of the name

    for (const auto& c : chips) {
        const bool on = c.preset == active;
        // the chosen view lit as in gr.bus~: tint, outline and text in the accent, no solid fill
        if (on) {
            g.setColor(st.hl.withAlpha(0.18f));
            g.fillRoundedRect(c.x, 2.5f, c.w, L.headerH - 4.0f, 3.0f);
            g.setColor(st.hl.withAlpha(0.85f));
            g.strokeRoundedRect(c.x + 0.5f, 3.0f, c.w - 1.0f, L.headerH - 5.0f, 3.0f, 1.0f);
        }
        g.setColor(on ? st.hl : st.text.withAlpha(0.7f));
        o.drawTextCY(g, c.label, c.x + 4.0f, cy, c.w, 7.0f);
    }
    plane::drawCollapseChevron(g, W, cy, st.text, st.expanded);
}

// ------------------------------------------------------------------ 3D sphere rendering

struct SphereGeom {
    float cx = 0.0f, cy = 0.0f, unitR = 50.0f, extent = 1.25f;
};

inline SphereGeom makeGeom(const plane::Layout& L, float extent) {
    const float R = L.side * 0.48f;
    return {L.px + L.side * 0.5f, L.py + L.side * 0.5f, R, extent};
}

// Zoomed far out the sphere gets small: markers shrink with it and the names are left out
inline float markerScale(const SphereGeom& sg) { return std::clamp(sg.unitR / sg.extent / 40.0f, 0.4f, 1.0f); }
inline bool roomForLabels(const SphereGeom& sg) { return sg.unitR / sg.extent >= 28.0f; }

// True when a nearer speaker sits on the same spot of the screen: its name would be written over this one
inline bool labelHidden(const Camera& cam, const SphereGeom& sg, const std::vector<Spk3D>& spk, size_t index) {
    const Vec3f w = toWorld(spk[index].az, spk[index].el, spk[index].r);
    const Proj p = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
    for (size_t i = 0; i < spk.size(); ++i) {
        if (i == index) continue;
        const Vec3f v = toWorld(spk[i].az, spk[i].el, spk[i].r);
        const Proj q = cam.project(v.x, v.y, v.z, sg.cx, sg.cy, sg.unitR, sg.extent);
        const bool nearer = q.camZ > p.camZ + 1e-4f || (std::abs(q.camZ - p.camZ) <= 1e-4f && i > index);
        if (nearer && std::abs(q.sx - p.sx) < 8.0f && std::abs(q.sy - p.sy) < 8.0f) return true;
    }
    return false;
}

// Strokes the back (frontHalf == false) or front (frontHalf == true) segments of a 3D closed curve.
template <size_t N>
void strokeCurveHalf(Graphics& g, const Camera& cam, const SphereGeom& sg,
                     const std::array<Vec3f, N>& pts, bool frontHalf, const Color& col, float lw) {
    std::array<Proj, N> pr;
    for (size_t i = 0; i < N; ++i)
        pr[i] = cam.project(pts[i].x, pts[i].y, pts[i].z, sg.cx, sg.cy, sg.unitR, sg.extent);
    g.setColor(col);
    Path run;
    bool open = false;
    for (size_t i = 0; i < N; ++i) {
        const size_t j = (i + 1) % N;
        const float midZ = 0.5f * (pr[i].camZ + pr[j].camZ);
        const bool isFront = cam.preset == ViewPreset::Top ? (pts[i].z >= -1e-3f) : (midZ >= 0.0f);
        if (isFront == frontHalf) {
            if (!open) { run.moveTo(pr[i].sx, pr[i].sy); open = true; }
            run.lineTo(pr[j].sx, pr[j].sy);
        } else if (open) {
            g.strokePath(run, lw);
            run = Path();
            open = false;
        }
    }
    if (open) g.strokePath(run, lw);
}

inline void fillEquatorialDisk(Graphics& g, const Camera& cam, const SphereGeom& sg, const plane::Style& st) {
    constexpr size_t N = 64;
    Path disk;
    for (size_t i = 0; i < N; ++i) {
        const float az = static_cast<float>(i) * (2.0f * kPi / static_cast<float>(N));
        const Proj p = cam.project(-std::sin(az), std::cos(az), 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        if (i == 0) disk.moveTo(p.sx, p.sy);
        else disk.lineTo(p.sx, p.sy);
    }
    disk.close();
    g.setColor(st.grid.withAlpha(st.dark ? 0.16f : 0.22f));
    g.fillPath(disk);
}

inline void drawSphereGrid(Graphics& g, const Camera& cam, const SphereGeom& sg, const plane::Style& st, bool frontHalf) {
    constexpr size_t N = 56;
    if (!frontHalf) {
        fillEquatorialDisk(g, cam, sg, st);
        // Unit-sphere outer rim silhouette (scaled to tangent perspective cone)
        const float limb = cam.ortho ? 1.0f : (kPerspDist / std::sqrt(kPerspDist * kPerspDist - 1.0f));
        const float rPx = (sg.unitR / sg.extent) * limb;
        g.setColor(st.border.withAlpha(0.55f));
        g.strokeEllipse(sg.cx - rPx, sg.cy - rPx, 2.0f * rPx, 2.0f * rPx, 1.0f);

        // Inner r=0.5 reference ring on equatorial plane
        std::array<Vec3f, N> inner;
        for (size_t i = 0; i < N; ++i) {
            const float a = static_cast<float>(i) * (2.0f * kPi / static_cast<float>(N));
            inner[i] = {-0.5f * std::sin(a), 0.5f * std::cos(a), 0.0f};
        }
        strokeCurveHalf(g, cam, sg, inner, false, st.grid.withAlpha(0.28f), 0.85f);
        strokeCurveHalf(g, cam, sg, inner, true, st.grid.withAlpha(0.28f), 0.85f);

        // Cross axes on equatorial plane (L-R, F-B)
        const Proj f = cam.project(0.0f, 1.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        const Proj b = cam.project(0.0f, -1.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        const Proj l = cam.project(-1.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        const Proj r = cam.project(1.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        g.setColor(st.text.withAlpha(0.18f));
        g.drawLine(f.sx, f.sy, b.sx, b.sy, 0.9f);
        g.drawLine(l.sx, l.sy, r.sx, r.sy, 0.9f);
        if (cam.preset != ViewPreset::Top) {
            const Proj top = cam.project(0.0f, 0.0f, 1.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
            const Proj bot = cam.project(0.0f, 0.0f, -1.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
            g.drawLine(top.sx, top.sy, bot.sx, bot.sy, 0.8f);
        }
    }

    // on a light background the grid color alone is too faint
    const Color grid = st.dark ? st.grid : Color::lerp(st.grid, st.text, 0.45f);
    const Color parCol = grid.withAlpha(frontHalf ? 0.55f : 0.22f);
    const Color eqCol = st.text.withAlpha(frontHalf ? 0.45f : 0.20f);
    const Color merCol = grid.withAlpha(frontHalf ? 0.45f : 0.18f);
    const float lwPar = frontHalf ? 1.0f : 0.8f;

    // Parallels: 0 (equator), +-30, +-60
    for (int elDeg : {-60, -30, 0, 30, 60}) {
        if (cam.preset == ViewPreset::Top && elDeg < 0) continue;
        std::array<Vec3f, N> ring;
        const float e = static_cast<float>(elDeg) * kDeg;
        const float ce = std::cos(e), se = std::sin(e);
        for (size_t i = 0; i < N; ++i) {
            const float a = static_cast<float>(i) * (2.0f * kPi / static_cast<float>(N));
            ring[i] = {-ce * std::sin(a), ce * std::cos(a), se};
        }
        strokeCurveHalf(g, cam, sg, ring, frontHalf, elDeg == 0 ? eqCol : parCol, elDeg == 0 ? 1.25f : lwPar);
    }

    // Meridians every 45 deg
    for (int azDeg : {0, 45, 90, 135}) {
        std::array<Vec3f, N> mer;
        const float a = static_cast<float>(azDeg) * kDeg;
        const float sa = std::sin(a), ca = std::cos(a);
        for (size_t i = 0; i < N; ++i) {
            const float p = static_cast<float>(i) * (2.0f * kPi / static_cast<float>(N));
            const float cp = std::cos(p), sp = std::sin(p);
            mer[i] = {-cp * sa, cp * ca, sp};
        }
        strokeCurveHalf(g, cam, sg, mer, frontHalf, merCol, (azDeg % 90 == 0 && frontHalf) ? 1.0f : 0.8f);
    }
}

template <class Obj>
void drawCardinalLabels(Obj& o, Graphics& g, const Camera& cam, const SphereGeom& sg, const plane::Style& st) {
    struct C { float x, y, z; const char* lbl; };
    const std::array<C, 5> pts{{
        {0.0f, 1.06f, 0.0f, "F"}, {0.0f, -1.06f, 0.0f, "B"},
        {-1.06f, 0.0f, 0.0f, "L"}, {1.06f, 0.0f, 0.0f, "R"},
        {0.0f, 0.0f, 1.07f, "Z"}
    }};
    if (!roomForLabels(sg)) return;
    for (size_t i = 0; i < pts.size(); ++i) {
        if (cam.preset == ViewPreset::Top && i == 4) continue;
        const Proj p = cam.project(pts[i].x, pts[i].y, pts[i].z, sg.cx, sg.cy, sg.unitR, sg.extent);
        // an axis seen end on would write its name over the head
        if (std::hypot(p.sx - sg.cx, p.sy - sg.cy) < 0.3f * sg.unitR / sg.extent) continue;
        const float a = 0.25f + 0.45f * p.depth;
        g.setColor(st.text.withAlpha(a));
        const float tw = o.textWidth(pts[i].lbl, 7.5f);
        o.drawTextCY(g, pts[i].lbl, p.sx - tw * 0.5f, p.sy, tw + 4.0f, 7.5f);
    }
}

// Minimalist 3D listener head at the origin (cranium + ears + front chevron)
inline void drawListenerHead(Graphics& g, const Camera& cam, const SphereGeom& sg, const plane::Style& st) {
    if (sg.unitR / sg.extent < 20.0f) {       // zoomed far out: a dot, the head would cover the sphere
        const Proj o = cam.project(0.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        g.setColor(st.text.withAlpha(0.7f));
        g.fillEllipse(o.sx - 2.0f, o.sy - 2.0f, 4.0f, 4.0f);
        return;
    }
    const Proj c = cam.project(0.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
    const float hr = std::clamp((sg.unitR / sg.extent) * 0.095f, 5.0f, 14.0f);
    const Proj nose = cam.project(0.0f, 0.145f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
    const Proj lEar = cam.project(-0.105f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
    const Proj rEar = cam.project( 0.105f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);

    // Nose cone / line when pointing away vs toward viewer
    if (nose.camZ < 0.0f) {
        g.setColor(st.text.withAlpha(0.45f));
        g.drawLine(c.sx, c.sy, nose.sx, nose.sy, 1.6f);
        g.fillEllipse(nose.sx - 2.0f, nose.sy - 2.0f, 4.0f, 4.0f);
    }
    auto drawEar = [&](const Proj& e) {
        g.setColor(st.bg);
        g.fillEllipse(e.sx - 2.4f, e.sy - 3.2f, 4.8f, 6.4f);
        g.setColor(st.text.withAlpha(0.55f));
        g.strokeEllipse(e.sx - 2.4f, e.sy - 3.2f, 4.8f, 6.4f, 1.1f);
    };
    if (lEar.camZ < 0.0f) drawEar(lEar);
    if (rEar.camZ < 0.0f) drawEar(rEar);

    g.setColor(Color::lerp(st.bg, st.text, st.dark ? 0.18f : 0.14f));
    g.fillEllipse(c.sx - hr, c.sy - hr, 2.0f * hr, 2.0f * hr);
    g.setColor(st.text.withAlpha(0.55f));
    g.strokeEllipse(c.sx - hr, c.sy - hr, 2.0f * hr, 2.0f * hr, 1.2f);

    if (lEar.camZ >= 0.0f) drawEar(lEar);
    if (rEar.camZ >= 0.0f) drawEar(rEar);
    if (nose.camZ >= 0.0f) {
        g.setColor(st.point.withAlpha(0.85f));
        g.drawLine(c.sx, c.sy, nose.sx, nose.sy, 1.8f);
        g.fillEllipse(nose.sx - 2.2f, nose.sy - 2.2f, 4.4f, 4.4f);
    }
}

inline void drawDropLine(Graphics& g, const Camera& cam, const SphereGeom& sg, const Vec3f& w, const Color& col,
                         bool radialSpoke, bool dropLine, float alpha) {
    const Proj p = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
    if (radialSpoke) {
        const Proj o = cam.project(0.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        g.setColor(col.withAlpha(0.28f * alpha));
        g.drawLine(o.sx, o.sy, p.sx, p.sy, 1.1f);
    }
    if (dropLine && std::abs(w.z) > 0.015f) {
        const Proj foot = cam.project(w.x, w.y, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        g.setColor(col.withAlpha(0.40f * alpha));
        g.drawLine(p.sx, p.sy, foot.sx, foot.sy, 1.0f);
        g.fillEllipse(foot.sx - 2.0f, foot.sy - 2.0f, 4.0f, 4.0f);
    }
}

template <class Obj>
void drawSpeakerMarker(Obj& o, Graphics& g, const plane::Style& st, const Proj& p, const Proj& centerProj,
                       const Spk3D& s, int index, bool selected, bool hover, float gainLevel, bool showLabel,
                       float size = 1.0f) {
    const float alpha = 0.45f + 0.55f * p.depth;
    const float sc = (0.85f + 0.25f * p.depth) * size;
    const float bw = (s.imaginary ? 6.5f : 7.5f) * sc;

    if (s.imaginary) {
        const Color col = (hover || selected ? st.hl : st.text).withAlpha(0.75f * alpha);
        Path diamond;
        diamond.moveTo(p.sx, p.sy - bw);
        diamond.lineTo(p.sx + bw, p.sy);
        diamond.lineTo(p.sx, p.sy + bw);
        diamond.lineTo(p.sx - bw, p.sy);
        diamond.close();
        g.setColor(st.bg.withAlpha(0.75f));
        g.fillPath(diamond);
        g.setColor(col);
        g.strokePath(diamond, selected ? 1.8f : 1.1f);
    } else {
        if (gainLevel > 0.02f) {
            const float r = bw + (2.0f + 8.0f * std::min(1.2f, gainLevel)) * size;
            g.setColor(st.hl.withAlpha(std::min(0.45f, 0.42f * gainLevel) * alpha));
            g.fillEllipse(p.sx - r, p.sy - r, 2.0f * r, 2.0f * r);
        }
        const Color rim = selected ? st.point : (hover ? st.hl : st.text.withAlpha(alpha));
        g.setColor(selected ? st.point : Color::lerp(st.bg, st.text, st.dark ? 0.22f : 0.12f));
        g.fillRoundedRect(p.sx - bw, p.sy - bw, 2.0f * bw, 2.0f * bw, 2.5f);
        g.setColor(rim);
        g.strokeRoundedRect(p.sx - bw, p.sy - bw, 2.0f * bw, 2.0f * bw, 2.5f, selected ? 1.7f : 1.1f);
        // tiny inward tick facing the listener
        const float dx = centerProj.sx - p.sx, dy = centerProj.sy - p.sy;
        const float dl = std::hypot(dx, dy);
        if (dl > 1.0f) {
            g.setColor((selected ? st.onPoint : st.text).withAlpha(0.7f * alpha));
            g.drawLine(p.sx, p.sy, p.sx + (dx / dl) * (bw * 0.72f), p.sy + (dy / dl) * (bw * 0.72f), 1.1f);
        }
    }

    if (showLabel) {
        const std::string lbl = s.name.empty() ? std::to_string(index) : s.name;
        const float lw = o.textWidth(lbl, 7.0f);
        g.setColor((selected ? st.point : st.text).withAlpha(0.9f * alpha));
        o.drawTextCY(g, lbl, p.sx - lw * 0.5f, p.sy - bw - 6.5f, lw + 4.0f, 7.0f);
    }
}

template <class Obj>
void drawSourceMarker(Obj& o, Graphics& g, const plane::Style& st, const SphereGeom& sg, const Proj& p, const Src3D& s, int index, const Color& col, bool selected, bool hover) {
    const float alpha = 0.45f + 0.55f * p.depth;
    const float r = plane::kHandle * (0.82f + 0.28f * p.depth);
    if (s.spread > 0.01f) {
        const float sr = std::max(r + 3.0f, s.spread * sg.unitR * 0.55f * p.persp);
        g.setColor(col.withAlpha(0.14f * alpha));
        g.fillEllipse(p.sx - sr, p.sy - sr, 2.0f * sr, 2.0f * sr);
        g.setColor(col.withAlpha((selected ? 0.65f : 0.35f) * alpha));
        g.strokeEllipse(p.sx - sr, p.sy - sr, 2.0f * sr, 2.0f * sr, 1.0f);
    }
    if (hover || selected) {
        g.setColor((hover ? st.hl : col).withAlpha(0.9f));
        g.strokeEllipse(p.sx - r - 2.5f, p.sy - r - 2.5f, 2.0f * r + 5.0f, 2.0f * r + 5.0f, 1.3f);
    }
    const Color c = col.withAlpha(alpha);
    g.setColor(selected ? c : st.bg.withAlpha(0.88f));
    g.fillEllipse(p.sx - r, p.sy - r, 2.0f * r, 2.0f * r);
    g.setColor(c);
    g.strokeEllipse(p.sx - r, p.sy - r, 2.0f * r, 2.0f * r, 1.4f);

    const std::string n = std::to_string(index);
    const float tw = o.textWidth(n, 7.5f);
    g.setColor((selected ? st.onPoint : st.text).withAlpha(0.95f * alpha));
    o.drawTextCY(g, n, p.sx - tw * 0.5f, p.sy, tw + 4.0f, 7.5f);
    if (!s.name.empty()) {
        const float nw = o.textWidth(s.name, 7.5f);
        g.setColor(st.text.withAlpha(0.9f * alpha));
        o.drawTextCY(g, s.name, p.sx - nw * 0.5f, p.sy + r + 7.0f, nw + 4.0f, 7.5f);
    }
}

inline void drawTrail3D(Graphics& g, const Camera& cam, const SphereGeom& sg, const std::deque<TrailPt>& pts,
                        const Color& col) {
    if (pts.size() < 2) return;
    const size_t n = pts.size();
    Proj prev = cam.project(pts[0].x, pts[0].y, pts[0].z, sg.cx, sg.cy, sg.unitR, sg.extent);
    for (size_t i = 1; i < n; ++i) {
        const Proj cur = cam.project(pts[i].x, pts[i].y, pts[i].z, sg.cx, sg.cy, sg.unitR, sg.extent);
        const float t = static_cast<float>(i) / static_cast<float>(n - 1);
        g.setColor(col.withAlpha((0.08f + 0.50f * t * t) * (0.45f + 0.55f * cur.depth)));
        g.drawLine(prev.sx, prev.sy, cur.sx, cur.sy, 1.0f + 1.2f * t);
        prev = cur;
    }
}

// ------------------------------------------------------------------ shared text & atom parsers

inline std::vector<gramsci::AtomValue> toAtomValues(int argc, const t_atom* argv) {
    std::vector<gramsci::AtomValue> out;
    out.reserve(static_cast<size_t>(std::max(0, argc)));
    for (int i = 0; i < argc; ++i) out.push_back(gramsci::AtomValue::fromAtom(argv[i]));
    return out;
}

using spk::parseSpkList;

}  // namespace sphere
}  // namespace gramsci

#endif
