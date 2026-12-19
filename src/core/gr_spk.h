/**
 * @file gr_spk.h
 * @brief Loudspeakers and sources of the spatialization objects: data, coordinates, the built-in layouts and the
 *        reading of speaker lists. No GUI and no Pd calls.
 *
 * World coordinates follow Ambisonics (ACN):
 *   x to the right, y to the front, z up; radius 1 is the reference unit sphere.
 *   az in (-180, 180] degrees (0 front, +90 left, -90 right), el in [-90, 90] degrees (+90 up).
 */
#ifndef GR_SPK_H
#define GR_SPK_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace gramsci {
namespace spk {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDeg = kPi / 180.0f;
constexpr float kRad = 180.0f / kPi;
constexpr float kMaxRadius = 100.0f;
constexpr float kPlaneElevation = 1.0f;     // degrees: speakers up to this far from the horizon are "on the plane"

struct Vec3f {
    float x = 0.0f, y = 0.0f, z = 0.0f;
};

struct Speaker {
    float az = 0.0f, el = 0.0f, r = 1.0f;
    bool imaginary = false;
    float gain = 1.0f;         // imaginary speakers: share of their signal given to the real ones
    std::string name;
    int channel = -1;          // output channel; -1: the next free one
    float weight = 1.0f;       // DBAP weight (reserved: 1 is neutral)
};

// A set of speakers and the length, in metres, of radius 1 (reserved: nothing reads it yet)
struct Arrangement {
    std::vector<Speaker> speakers;
    float unit = 1.0f;
};

struct Source {
    float az = 0.0f, el = 0.0f, r = 1.0f;
    float spread = 0.0f;
    std::string name;
    bool active = true;        // a removed source keeps its index, and its channel is silent
};

// ------------------------------------------------------------------ coordinates

inline float wrap180(float a) {
    a = std::fmod(a + 180.0f, 360.0f);
    if (a < 0.0f) a += 360.0f;
    a -= 180.0f;
    if (std::abs(a + 180.0f) < 1e-4f) a = 180.0f;
    return std::abs(a) < 1e-5f ? 0.0f : a;
}

inline void sphericalToWorld(float az, float el, float r, float& wx, float& wy, float& wz) {
    const float a = az * kDeg, e = el * kDeg;
    const float ce = std::cos(e);
    wx = -r * ce * std::sin(a);
    wy =  r * ce * std::cos(a);
    wz =  r * std::sin(e);
    if (std::abs(wx) < 1e-6f) wx = 0.0f;
    if (std::abs(wy) < 1e-6f) wy = 0.0f;
    if (std::abs(wz) < 1e-6f) wz = 0.0f;
}

inline Vec3f toWorld(float az, float el, float r = 1.0f) {
    Vec3f v;
    sphericalToWorld(az, el, r, v.x, v.y, v.z);
    return v;
}

inline void worldToSpherical(float wx, float wy, float wz, float& az, float& el, float& r) {
    r = std::sqrt(wx * wx + wy * wy + wz * wz);
    if (r < 1e-6f) {
        az = 0.0f;
        el = 0.0f;
        r = 0.0f;
        return;
    }
    el = std::asin(std::clamp(wz / r, -1.0f, 1.0f)) * kRad;
    az = std::hypot(wx, wy) > 1e-6f ? wrap180(std::atan2(-wx, wy) * kRad) : 0.0f;
    if (std::abs(el) < 1e-4f) el = 0.0f;
}

// ------------------------------------------------------------------ built-in layouts
//
// One table for every object. Angles are double (the decoder designs its matrix with them), channels count from 0
// and the layouts with a subwoofer leave channel 3 free.

struct LayoutSpeaker {
    double az, el;
    int channel;
    const char* name;
};

inline double wrapAzimuthD(double a) {
    a = std::fmod(a, 360.0);
    if (a > 180.0) a -= 360.0;
    if (a <= -180.0) a += 360.0;
    return a;
}

inline void layoutRing(int n, double offset, std::vector<LayoutSpeaker>& out) {
    for (int i = 0; i < n; ++i) out.push_back({wrapAzimuthD(offset + i * 360.0 / n), 0.0, i, ""});
}

// The canonical names: stereo (also stereo_allrad), 3.0 (lcr), quad, 5.0, 5.1, 7.0, 7.1, 5.1.4, 7.1.4, hexagon,
// octagon, cube, dome, octahedron. `angle` is the half angle of stereo. Rings go counter-clockwise.
inline bool layoutTable(const std::string& name, double angle, std::vector<LayoutSpeaker>& out);

// "<layout>_pairs": the same speakers renumbered in left/right pairs from the front to the back, channels 2k (left,
// positive azimuth) and 2k+1 (right) for row k, rows by increasing |azimuth| and then elevation. Only layouts whose
// speakers all have a mirror partner (stereo, quad, hexagon, octagon, cube) qualify: a centre or a subwoofer does not.
inline bool layoutPairsBase(const std::string& name, std::string& base) {
    static const std::string suffix = "_pairs";
    if (name.size() <= suffix.size() || name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0)
        return false;
    base = name.substr(0, name.size() - suffix.size());
    return true;
}

inline bool layoutPairsTable(const std::string& base, double angle, std::vector<LayoutSpeaker>& out) {
    std::vector<LayoutSpeaker> t;
    if (!layoutTable(base, angle, t) || t.empty() || t.size() % 2 != 0) return false;
    std::vector<LayoutSpeaker> lefts;
    std::vector<bool> used(t.size(), false);
    for (size_t i = 0; i < t.size(); ++i) {
        if (used[i] || t[i].az <= 0.0 || t[i].az >= 180.0) continue;
        for (size_t j = 0; j < t.size(); ++j) {
            if (used[j] || j == i) continue;
            if (std::fabs(t[j].az + t[i].az) < 1e-6 && std::fabs(t[j].el - t[i].el) < 1e-6) {
                used[i] = used[j] = true;
                lefts.push_back(t[i]);
                break;
            }
        }
    }
    for (bool u : used)
        if (!u) return false;
    std::stable_sort(lefts.begin(), lefts.end(), [](const LayoutSpeaker& a, const LayoutSpeaker& b) {
        if (std::fabs(a.az - b.az) > 1e-6) return a.az < b.az;
        return a.el > b.el;
    });
    out.clear();
    int ch = 0;
    for (size_t k = 0; k < lefts.size(); ++k) {
        out.push_back({lefts[k].az, lefts[k].el, ch++, ""});
        out.push_back({-lefts[k].az, lefts[k].el, ch++, ""});
    }
    return true;
}

inline bool layoutTable(const std::string& name, double angle, std::vector<LayoutSpeaker>& out) {
    {
        std::string base;
        if (layoutPairsBase(name, base)) return layoutPairsTable(base, angle, out);
    }
    std::vector<LayoutSpeaker> v;
    int ch = 0;
    auto add = [&](double az, double el, const char* nm) { v.push_back({az, el, ch++, nm}); };
    if (name == "stereo" || name == "stereo_allrad") {
        add(angle, 0, "L"); add(-angle, 0, "R");
    } else if (name == "3.0") {
        add(30, 0, "L"); add(0, 0, "C"); add(-30, 0, "R");
    } else if (name == "quad") {
        add(45, 0, "L"); add(-45, 0, "R"); add(135, 0, "Ls"); add(-135, 0, "Rs");
    } else if (name == "5.0" || name == "5.1" || name == "5.1.4" || name == "7.0" || name == "7.1" || name == "7.1.4") {
        // channel order L R C LFE (when present) then the surrounds, as in WAVE files
        add(30, 0, "L"); add(-30, 0, "R"); add(0, 0, "C");
        if (name != "5.0" && name != "7.0") ++ch;
        if (name[0] == '5') {
            add(110, 0, "Ls"); add(-110, 0, "Rs");
        } else {
            add(135, 0, "Lrs"); add(-135, 0, "Rrs"); add(90, 0, "Ls"); add(-90, 0, "Rs");
        }
        if (name.size() == 5) {         // .4: four height speakers
            add(45, 45, "Ltf"); add(-45, 45, "Rtf"); add(135, 45, "Ltr"); add(-135, 45, "Rtr");
        }
    } else if (name == "hexagon") {
        layoutRing(6, 30.0, v);
    } else if (name == "octagon") {
        layoutRing(8, 22.5, v);
    } else if (name == "cube") {
        const double el = 35.264;
        add(45, el, "Ufl"); add(-45, el, "Ufr"); add(135, el, "Ubl"); add(-135, el, "Ubr");
        add(45, -el, "Dfl"); add(-45, -el, "Dfr"); add(135, -el, "Dbl"); add(-135, -el, "Dbr");
    } else if (name == "dome") {
        layoutRing(8, 22.5, v);
        ch = 8;
        add(45, 45, "Tfl"); add(-45, 45, "Tfr"); add(135, 45, "Tbl"); add(-135, 45, "Tbr");
        add(0, 90, "Z");
    } else if (name == "octahedron") {
        add(0, 0, "F"); add(90, 0, "L"); add(180, 0, "B"); add(-90, 0, "R");
        add(0, 90, "T"); add(0, -90, "Bt");
    } else {
        return false;
    }
    out = std::move(v);
    return true;
}

inline std::vector<Speaker> speakerRing(int n, float offset = 0.0f, float el = 0.0f) {
    n = std::clamp(n, 1, 64);
    std::vector<Speaker> v;
    v.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        v.push_back({wrap180(offset + static_cast<float>(i) * (360.0f / static_cast<float>(n))), el, 1.0f, false, 1.0f, "", -1, 1.0f});
    return v;
}

// Speakers in pairs from the front of the room to the back: channel 2k is the left speaker and 2k+1 the right one
// of row k (channels count from 0). Row azimuths run from `front` (row 0) to `back` (last row), evenly spaced;
// a single row sits at `front`. Left is a positive azimuth. Each speaker keeps the channel of its index.
inline std::vector<Speaker> speakerPairs(int rows, float front = 30.0f, float back = 150.0f, float el = 0.0f) {
    rows = std::clamp(rows, 1, 32);
    front = std::clamp(std::fabs(front), 0.0f, 180.0f);
    back = std::clamp(std::fabs(back), 0.0f, 180.0f);
    std::vector<Speaker> v;
    v.reserve(static_cast<size_t>(rows) * 2);
    for (int k = 0; k < rows; ++k) {
        const float a = rows == 1 ? front : front + (back - front) * static_cast<float>(k) / static_cast<float>(rows - 1);
        for (int side = 0; side < 2; ++side) {
            Speaker sp;
            sp.az = wrap180(side == 0 ? a : -a);
            sp.el = el;
            sp.name = (side == 0 ? "L" : "R") + std::to_string(k + 1);
            sp.channel = 2 * k + side;
            v.push_back(std::move(sp));
        }
    }
    return v;
}

// Layouts natively accepted by [gr.amb.dec~ layout <name>]
inline bool isAmbDecLayout(const std::string& given) {
    std::string name = given, base;
    if (layoutPairsBase(given, base)) name = base;
    return name == "stereo" || name == "stereo_allrad" || name == "quad" || name == "5.0" || name == "5.1" ||
           name == "7.0" || name == "7.1" || name == "5.1.4" || name == "7.1.4" || name == "hexagon" ||
           name == "octagon" || name == "cube";
}

inline bool isNumericLayout(const std::string& s) { return s == "5" || s == "7" || s == "5.1" || s == "7.1"; }

// A layout as the speaker editor and the 3D panner know it. Short names (lcr, 5, 7, hexa, octo) are accepted.
inline bool layoutByName(const std::string& raw, std::vector<Speaker>& out, std::string* canonical = nullptr) {
    std::string s = raw, suffix;
    {
        std::string b;
        if (layoutPairsBase(raw, b)) {
            s = b;
            suffix = "_pairs";
        }
    }
    if (s == "lcr") s = "3.0";
    else if (s == "5") s = "5.0";
    else if (s == "7") s = "7.0";
    else if (s == "hexa") s = "hexagon";
    else if (s == "octo") s = "octagon";
    s += suffix;

    std::vector<LayoutSpeaker> table;
    if (!layoutTable(s, 30.0, table)) return false;
    // only the layouts with a subwoofer fix the channels; in the others each speaker takes the next free one
    const bool fixedChannels = s == "5.1" || s == "7.1" || s == "5.1.4" || s == "7.1.4";
    std::vector<Speaker> v;
    v.reserve(table.size());
    for (const auto& t : table) {
        Speaker sp;
        sp.az = static_cast<float>(t.az);
        sp.el = static_cast<float>(t.el);
        sp.name = t.name;
        if (!suffix.empty()) sp.name = (t.channel % 2 == 0 ? "L" : "R") + std::to_string(t.channel / 2 + 1);
        sp.channel = fixedChannels ? t.channel : -1;
        v.push_back(std::move(sp));
    }
    out = std::move(v);
    if (canonical) *canonical = s;
    return true;
}

// layout name | ring <n> [offset] [el] | pairs <rows> [front] [back] [el] | triples <az el r ...> (allow3D) or pairs <az el ...>.
// `Words` is a sequence of atoms with the members is_symbol, f and raw (the text of the atom).
template <class Words>
bool parseSpkList(const Words& w, std::vector<Speaker>& out, std::string& outLayout, bool allow3D) {
    if (w.empty()) return false;
    std::string canon;
    if (w.size() == 1 && (w[0].is_symbol || isNumericLayout(w[0].raw)) && layoutByName(w[0].raw, out, &canon)) {
        outLayout = canon;
        return true;
    }
    if (w[0].is_symbol && w[0].raw == "ring" && w.size() >= 2 && !w[1].is_symbol) {
        const int n = std::clamp(static_cast<int>(w[1].f), 1, 64);
        const float off = w.size() >= 3 && !w[2].is_symbol ? w[2].f : 0.0f;
        const float el = w.size() >= 4 && !w[3].is_symbol ? std::clamp(w[3].f, -90.0f, 90.0f) : 0.0f;
        out = speakerRing(n, off, el);
        outLayout = "custom";
        return true;
    }
    if (w[0].is_symbol && w[0].raw == "pairs" && w.size() >= 2 && !w[1].is_symbol) {
        const auto opt = [&](size_t i, float d) { return w.size() > i && !w[i].is_symbol ? w[i].f : d; };
        out = speakerPairs(static_cast<int>(w[1].f), opt(2, 30.0f), opt(3, 150.0f), std::clamp(opt(4, 0.0f), -90.0f, 90.0f));
        outLayout = "custom";
        return true;
    }
    const size_t stride = allow3D ? 3 : 2;
    if (w.size() < stride || w.size() % stride != 0) return false;
    std::vector<Speaker> v;
    for (size_t i = 0; i < w.size(); i += stride) {
        for (size_t k = 0; k < stride; ++k)
            if (w[i + k].is_symbol) return false;
        Speaker sp;
        sp.az = wrap180(w[i].f);
        sp.el = std::clamp(w[i + 1].f, -90.0f, 90.0f);
        if (allow3D) sp.r = std::clamp(w[i + 2].f, 0.05f, kMaxRadius);
        v.push_back(std::move(sp));
    }
    out = std::move(v);
    outLayout = "custom";
    return true;
}

}  // namespace spk
}  // namespace gramsci

#endif
