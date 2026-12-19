/**
 * @file gr_poly_player.h
 * @brief Allocation-free polyphonic slice player engine shared by gr.buf~ and gr.playlist~
 *
 * Each active voice has a unique identifier (integer >= 0 or symbol), a normalized or sample slice
 * [start, end], an independent playback rate (positive or negative, 4-point Hermite interpolation),
 * loop flag, gain, and envelope (gate, hann, sine, tri, tukey, asr with easing curve, perc, or any
 * Pd garray table).
 */

#pragma once

#include "m_pd.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

namespace gramsci {
namespace poly {

constexpr int kMaxVoices = 64;
constexpr int kDoneQueueCap = 128;
constexpr float kPi = 3.14159265358979323846f;

// Allocation-free easing curve specification (matches gramsci::Easing names)
enum class CurveId : uint8_t {
    Linear, Power, Hann,
    SineIn, SineOut, SineInOut,
    QuadIn, QuadOut, QuadInOut,
    CubicIn, CubicOut, CubicInOut,
    QuartIn, QuartOut, QuartInOut,
    QuintIn, QuintOut, QuintInOut,
    ExpoIn, ExpoOut, ExpoInOut,
    CircIn, CircOut, CircInOut,
    BackIn, BackOut,
    ElasticOut,
    BounceIn, BounceOut
};

struct CurveSpec {
    CurveId id = CurveId::Linear;
    float p1 = 0.0f;
    float p2 = 0.0f;
};

inline CurveSpec parseCurve(const std::string& raw, float p1 = 0.0f, float p2 = 0.0f) {
    CurveSpec s{CurveId::Linear, p1, p2};
    if (raw.empty() || raw == "linear" || raw == "line") return s;

    std::string m = raw;
    const size_t sp = raw.find_first_of(" \t");
    if (sp != std::string::npos) {
        m = raw.substr(0, sp);
        if (s.p1 == 0.0f && s.p2 == 0.0f) {
            const char* cur = raw.c_str() + sp;
            char* next = nullptr;
            const float v1 = std::strtof(cur, &next);
            if (next != cur) {
                s.p1 = v1;
                cur = next;
                const float v2 = std::strtof(cur, &next);
                if (next != cur) s.p2 = v2;
            }
        }
        if (m.empty() || m == "linear" || m == "line") return s;
    }

    char* endp = nullptr;
    const float pw = std::strtof(m.c_str(), &endp);
    if (endp != m.c_str() && *endp == '\0') {
        if (pw != 0.0f) { s.id = CurveId::Power; s.p1 = pw; }
        return s;
    }

    if      (m == "hann")        s.id = CurveId::Hann;
    else if (m == "sine-in")     s.id = CurveId::SineIn;
    else if (m == "sine-out")    s.id = CurveId::SineOut;
    else if (m == "sine-inout")  s.id = CurveId::SineInOut;
    else if (m == "quad-in")     s.id = CurveId::QuadIn;
    else if (m == "quad-out")    s.id = CurveId::QuadOut;
    else if (m == "quad-inout")  s.id = CurveId::QuadInOut;
    else if (m == "cubic-in")    s.id = CurveId::CubicIn;
    else if (m == "cubic-out")   s.id = CurveId::CubicOut;
    else if (m == "cubic-inout") s.id = CurveId::CubicInOut;
    else if (m == "quart-in")    s.id = CurveId::QuartIn;
    else if (m == "quart-out")   s.id = CurveId::QuartOut;
    else if (m == "quart-inout") s.id = CurveId::QuartInOut;
    else if (m == "quint-in")    s.id = CurveId::QuintIn;
    else if (m == "quint-out")   s.id = CurveId::QuintOut;
    else if (m == "quint-inout") s.id = CurveId::QuintInOut;
    else if (m == "expo-in")     s.id = CurveId::ExpoIn;
    else if (m == "expo-out")    s.id = CurveId::ExpoOut;
    else if (m == "expo-inout")  s.id = CurveId::ExpoInOut;
    else if (m == "circ-in")     s.id = CurveId::CircIn;
    else if (m == "circ-out")    s.id = CurveId::CircOut;
    else if (m == "circ-inout")  s.id = CurveId::CircInOut;
    else if (m == "back-in")     s.id = CurveId::BackIn;
    else if (m == "back-out")    s.id = CurveId::BackOut;
    else if (m == "elastic-out") s.id = CurveId::ElasticOut;
    else if (m == "bounce-in")   s.id = CurveId::BounceIn;
    else if (m == "bounce-out")  s.id = CurveId::BounceOut;
    return s;
}

inline float evalBounceOut(float t) {
    const float n1 = 7.5625f, d1 = 2.75f;
    if (t < 1.0f / d1) return n1 * t * t;
    if (t < 2.0f / d1) { t -= 1.5f / d1; return n1 * t * t + 0.75f; }
    if (t < 2.5f / d1) { t -= 2.25f / d1; return n1 * t * t + 0.9375f; }
    t -= 2.625f / d1;
    return n1 * t * t + 0.984375f;
}

inline float evalCurve(float t, const CurveSpec& s) {
    t = std::clamp(t, 0.0f, 1.0f);
    switch (s.id) {
        case CurveId::Linear: return t;
        case CurveId::Power:
            return (s.p1 > 0.0f) ? std::pow(t, s.p1) : (1.0f - std::pow(1.0f - t, std::fabs(s.p1)));
        case CurveId::Hann:      return 0.5f * (1.0f - std::cos(kPi * t));
        case CurveId::SineIn:    return 1.0f - std::cos((t * kPi) * 0.5f);
        case CurveId::SineOut:   return std::sin((t * kPi) * 0.5f);
        case CurveId::SineInOut: return -(std::cos(kPi * t) - 1.0f) * 0.5f;
        case CurveId::QuadIn:    return t * t;
        case CurveId::QuadOut:   return 1.0f - (1.0f - t) * (1.0f - t);
        case CurveId::QuadInOut: return t < 0.5f ? 2.0f * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 2.0f) * 0.5f;
        case CurveId::CubicIn:    return t * t * t;
        case CurveId::CubicOut:   return 1.0f - std::pow(1.0f - t, 3.0f);
        case CurveId::CubicInOut: return t < 0.5f ? 4.0f * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f;
        case CurveId::QuartIn:    return t * t * t * t;
        case CurveId::QuartOut:   return 1.0f - std::pow(1.0f - t, 4.0f);
        case CurveId::QuartInOut: return t < 0.5f ? 8.0f * t * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 4.0f) * 0.5f;
        case CurveId::QuintIn:    return std::pow(t, 5.0f);
        case CurveId::QuintOut:   return 1.0f - std::pow(1.0f - t, 5.0f);
        case CurveId::QuintInOut: return t < 0.5f ? 16.0f * std::pow(t, 5.0f) : 1.0f - std::pow(-2.0f * t + 2.0f, 5.0f) * 0.5f;
        case CurveId::ExpoIn:    return t == 0.0f ? 0.0f : std::pow(2.0f, 10.0f * t - 10.0f);
        case CurveId::ExpoOut:   return t == 1.0f ? 1.0f : 1.0f - std::pow(2.0f, -10.0f * t);
        case CurveId::ExpoInOut:
            if (t == 0.0f || t == 1.0f) return t;
            return t < 0.5f ? std::pow(2.0f, 20.0f * t - 10.0f) * 0.5f
                            : (2.0f - std::pow(2.0f, -20.0f * t + 10.0f)) * 0.5f;
        case CurveId::CircIn:    return 1.0f - std::sqrt(std::max(0.0f, 1.0f - t * t));
        case CurveId::CircOut:   return std::sqrt(std::max(0.0f, 1.0f - (t - 1.0f) * (t - 1.0f)));
        case CurveId::CircInOut:
            return t < 0.5f
                ? (1.0f - std::sqrt(std::max(0.0f, 1.0f - 4.0f * t * t))) * 0.5f
                : (std::sqrt(std::max(0.0f, 1.0f - (-2.0f * t + 2.0f) * (-2.0f * t + 2.0f))) + 1.0f) * 0.5f;
        case CurveId::BackIn: {
            const float c1 = (s.p1 != 0.0f) ? s.p1 : 1.70158f;
            return (c1 + 1.0f) * t * t * t - c1 * t * t;
        }
        case CurveId::BackOut: {
            const float c1 = (s.p1 != 0.0f) ? s.p1 : 1.70158f;
            const float u = t - 1.0f;
            return 1.0f + (c1 + 1.0f) * u * u * u + c1 * u * u;
        }
        case CurveId::ElasticOut: {
            if (t == 0.0f || t == 1.0f) return t;
            const float a = (s.p1 >= 1.0f) ? s.p1 : 1.0f;
            const float p = (s.p2 > 0.0f) ? s.p2 : 0.3f;
            const float sh = p / (2.0f * kPi) * std::asin(1.0f / a);
            return a * std::pow(2.0f, -10.0f * t) * std::sin((t - sh) * (2.0f * kPi) / p) + 1.0f;
        }
        case CurveId::BounceOut: return evalBounceOut(t);
        case CurveId::BounceIn:  return 1.0f - evalBounceOut(1.0f - t);
    }
    return t;
}

// Unique voice identifier (0-based integer, Pd symbol, or implicit clip button voice)
struct VoiceId {
    bool is_sym = false;
    bool implicit_clip = false;
    bool shadow = false;          // short fade-out clone when re-triggering an active voice
    int num = 0;
    t_symbol* sym = nullptr;

    static VoiceId fromInt(int id) {
        VoiceId v; v.num = id; return v;
    }
    static VoiceId clipButton(int clipIdx) {
        VoiceId v; v.implicit_clip = true; v.num = clipIdx; return v;
    }
    static VoiceId fromAtom(const t_atom& a) {
        VoiceId v;
        if (a.a_type == A_SYMBOL && a.a_w.w_symbol) {
            v.is_sym = true;
            v.sym = a.a_w.w_symbol;
        } else {
            v.num = static_cast<int>(atom_getfloat(&a));
        }
        return v;
    }

    void toAtom(t_atom& out) const {
        if (is_sym && sym) SETSYMBOL(&out, sym);
        else SETFLOAT(&out, static_cast<t_float>(num));
    }

    std::string toString() const {
        if (is_sym && sym && sym->s_name) return sym->s_name;
        return std::to_string(num);
    }

    uint32_t hash() const {
        uint32_t h = 2166136261u;
        if (is_sym && sym && sym->s_name) {
            for (const char* p = sym->s_name; *p; ++p) {
                h ^= static_cast<uint8_t>(*p);
                h *= 16777619u;
            }
        } else {
            uint32_t v = static_cast<uint32_t>(num);
            h ^= (v & 0xFFu); h *= 16777619u;
            h ^= ((v >> 8) & 0xFFu); h *= 16777619u;
            h ^= ((v >> 16) & 0xFFu); h *= 16777619u;
            h ^= ((v >> 24) & 0xFFu); h *= 16777619u;
        }
        return h;
    }

    bool operator==(const VoiceId& o) const {
        if (shadow != o.shadow || implicit_clip != o.implicit_clip || is_sym != o.is_sym) return false;
        return is_sym ? (sym == o.sym) : (num == o.num);
    }
};

// Per-voice envelope specification
enum class EnvKind : uint8_t {
    Gate,     // flat 1.0 with short anti-click micro-fade (p1 = fade ms, default 2 ms; 0 = raw rect)
    Hann,     // 0.5 * (1 - cos(2*pi*u))
    Sine,     // sin(pi*u)
    Tri,      // triangle with peak at p1 (default 0.5)
    Tukey,    // cosine-tapered window (p1 = total tapered fraction 0..1, default 0.35)
    Asr,      // attack (p1 ms) + sustain + release (p2 ms), shaped by CurveSpec
    Perc,     // fast sine attack (p1 fraction, default 0.04) + exponential decay (p2 power, default 4)
    Table     // Pd garray lookup over u in [0, 1]
};

struct EnvSpec {
    EnvKind kind = EnvKind::Gate;
    float p1 = -1.0f;
    float p2 = -1.0f;
    t_symbol* table_sym = nullptr;
    CurveSpec curve{};
};

inline EnvSpec parseEnv(const std::string& rawName, float p1, float p2, const CurveSpec& defaultCurve) {
    EnvSpec e;
    e.p1 = p1;
    e.p2 = p2;
    e.curve = defaultCurve;

    if (rawName.empty() || rawName == "gate" || rawName == "rect") {
        e.kind = EnvKind::Gate;
        if (e.p1 < 0.0f) e.p1 = 2.0f;
    } else if (rawName == "none") {
        e.kind = EnvKind::Gate;
        e.p1 = 0.0f;
    } else if (rawName == "hann") {
        e.kind = EnvKind::Hann;
    } else if (rawName == "sin" || rawName == "sine") {
        e.kind = EnvKind::Sine;
    } else if (rawName == "tri" || rawName == "triangle") {
        e.kind = EnvKind::Tri;
    } else if (rawName == "tukey" || rawName == "trap") {
        e.kind = EnvKind::Tukey;
    } else if (rawName == "asr" || rawName == "ar" || rawName == "fade") {
        e.kind = EnvKind::Asr;
        if (e.p1 < 0.0f) e.p1 = 10.0f;
        if (e.p2 < 0.0f) e.p2 = e.p1;
    } else if (rawName == "perc" || rawName == "exp") {
        e.kind = EnvKind::Perc;
    } else {
        e.kind = EnvKind::Table;
        e.table_sym = gensym(rawName.c_str());
    }
    return e;
}

// Parse optional [<env> [<p1> [<p2> [<curve>]]]] and optional inline [loop|@loop [0|1]] starting at idx
inline EnvSpec parseEnvAtoms(int argc, const t_atom* argv, int idx,
                             const EnvSpec& fallback, const CurveSpec& defaultCurve,
                             int8_t* outInlineLoop = nullptr) {
    if (outInlineLoop) *outInlineLoop = -1;
    std::array<t_atom, 16> clean{};
    int nClean = 0;
    for (int i = idx; i < argc; ++i) {
        if (argv[i].a_type == A_SYMBOL && argv[i].a_w.w_symbol && argv[i].a_w.w_symbol->s_name) {
            const std::string tok = argv[i].a_w.w_symbol->s_name;
            if (tok == "loop" || tok == "@loop" || tok == "vloop" || tok == "@vloop") {
                bool val = true;
                if (i + 1 < argc && argv[i + 1].a_type == A_FLOAT) {
                    val = (atom_getfloat(&argv[i + 1]) != 0.0f);
                    ++i;
                }
                if (outInlineLoop) *outInlineLoop = val ? 1 : 0;
                continue;
            }
        }
        if (nClean < static_cast<int>(clean.size())) {
            clean[static_cast<size_t>(nClean++)] = argv[i];
        }
    }

    if (nClean <= 0) {
        EnvSpec out = fallback;
        out.curve = defaultCurve;
        return out;
    }
    std::string name;
    if (clean[0].a_type == A_SYMBOL && clean[0].a_w.w_symbol) {
        name = clean[0].a_w.w_symbol->s_name;
    } else {
        return fallback;
    }
    const float p1 = (1 < nClean && clean[1].a_type == A_FLOAT) ? atom_getfloat(&clean[1]) : -1.0f;
    const float p2 = (2 < nClean && clean[2].a_type == A_FLOAT) ? atom_getfloat(&clean[2]) : -1.0f;
    CurveSpec curve = defaultCurve;
    if (3 < nClean && clean[3].a_type == A_SYMBOL && clean[3].a_w.w_symbol) {
        curve = parseCurve(clean[3].a_w.w_symbol->s_name);
    } else if (2 < nClean && clean[2].a_type == A_SYMBOL && clean[2].a_w.w_symbol) {
        curve = parseCurve(clean[2].a_w.w_symbol->s_name);
    } else if (1 < nClean && clean[1].a_type == A_SYMBOL && clean[1].a_w.w_symbol) {
        curve = parseCurve(clean[1].a_w.w_symbol->s_name);
    }
    return parseEnv(name, p1, p2, curve);
}

inline float evalEnv(const EnvSpec& e, float u, double distFromTravelStartFrames,
                     double distToTravelEndFrames, double absStepPerSample, float hostSr, bool looping) {
    (void)looping;
    u = std::clamp(u, 0.0f, 1.0f);
    switch (e.kind) {
        case EnvKind::Gate: {
            if (e.p1 <= 0.0f) return 1.0f;
            const double fadeFrames = std::max(1.0, static_cast<double>(e.p1 * 0.001f * hostSr) * std::max(1e-4, absStepPerSample));
            const double d = std::min(distFromTravelStartFrames, distToTravelEndFrames);
            return (d < fadeFrames) ? static_cast<float>(std::clamp(d / fadeFrames, 0.0, 1.0)) : 1.0f;
        }
        case EnvKind::Hann:
            return 0.5f * (1.0f - std::cos(2.0f * kPi * u));
        case EnvKind::Sine:
            return std::sin(kPi * u);
        case EnvKind::Tri: {
            const float pk = (e.p1 > 0.001f && e.p1 < 0.999f) ? e.p1 : 0.5f;
            return (u < pk) ? (u / pk) : ((1.0f - u) / (1.0f - pk));
        }
        case EnvKind::Tukey: {
            const float alpha = (e.p1 >= 0.0f) ? std::clamp(e.p1, 0.0f, 1.0f) : 0.35f;
            const float half = 0.5f * alpha;
            if (half <= 1e-5f) return 1.0f;
            if (u < half) return 0.5f * (1.0f - std::cos(kPi * u / half));
            if (u > 1.0f - half) return 0.5f * (1.0f - std::cos(kPi * (1.0f - u) / half));
            return 1.0f;
        }
        case EnvKind::Asr: {
            const double step = std::max(1e-4, absStepPerSample);
            float attGain = 1.0f, relGain = 1.0f;
            if (e.p1 > 0.0f) {
                const double attFrames = std::max(1.0, static_cast<double>(e.p1 * 0.001f * hostSr) * step);
                if (distFromTravelStartFrames < attFrames) {
                    attGain = evalCurve(static_cast<float>(distFromTravelStartFrames / attFrames), e.curve);
                }
            }
            if (e.p2 > 0.0f) {
                const double relFrames = std::max(1.0, static_cast<double>(e.p2 * 0.001f * hostSr) * step);
                if (distToTravelEndFrames < relFrames) {
                    relGain = evalCurve(static_cast<float>(distToTravelEndFrames / relFrames), e.curve);
                }
            }
            return attGain * relGain;
        }
        case EnvKind::Perc: {
            const float att = (e.p1 > 0.001f && e.p1 < 0.99f) ? e.p1 : 0.04f;
            const float pwr = (e.p2 > 0.05f) ? e.p2 : 4.0f;
            if (u < att) return std::sin(0.5f * kPi * (u / att));
            return std::pow(std::max(0.0f, (1.0f - u) / (1.0f - att)), pwr);
        }
        case EnvKind::Table: {
            if (!e.table_sym) return 1.0f;
            t_garray* ga = reinterpret_cast<t_garray*>(pd_findbyclass(e.table_sym, garray_class));
            if (!ga) return 1.0f;
            int sz = 0;
            t_word* vec = nullptr;
            if (!garray_getfloatwords(ga, &sz, &vec) || !vec || sz < 1) return 1.0f;
            if (sz == 1) return vec[0].w_float;
            const float pos = u * static_cast<float>(sz - 1);
            const int i0 = std::clamp(static_cast<int>(pos), 0, sz - 1);
            const int i1 = std::min(sz - 1, i0 + 1);
            const float frac = pos - static_cast<float>(i0);
            return vec[i0].w_float + frac * (vec[i1].w_float - vec[i0].w_float);
        }
    }
    return 1.0f;
}

constexpr int kVisEnvSize = 64;

// Pre-sample a Pd array table envelope on the Pd thread so the UI render thread never calls pd_findbyclass
inline void buildVisEnvLut(const EnvSpec& e, std::array<float, kVisEnvSize>& lut) {
    if (e.kind == EnvKind::Table && e.table_sym) {
        t_garray* ga = reinterpret_cast<t_garray*>(pd_findbyclass(e.table_sym, garray_class));
        int sz = 0;
        t_word* vec = nullptr;
        if (ga && garray_getfloatwords(ga, &sz, &vec) && vec && sz >= 1) {
            for (int i = 0; i < kVisEnvSize; ++i) {
                const float u = static_cast<float>(i) / static_cast<float>(kVisEnvSize - 1);
                if (sz == 1) {
                    lut[static_cast<size_t>(i)] = std::clamp(vec[0].w_float, 0.0f, 1.0f);
                } else {
                    const float pos = u * static_cast<float>(sz - 1);
                    const int i0 = std::clamp(static_cast<int>(pos), 0, sz - 1);
                    const int i1 = std::min(sz - 1, i0 + 1);
                    const float frac = pos - static_cast<float>(i0);
                    const float val = vec[i0].w_float + frac * (vec[i1].w_float - vec[i0].w_float);
                    lut[static_cast<size_t>(i)] = std::clamp(val, 0.0f, 1.0f);
                }
            }
            return;
        }
    }
    lut.fill(1.0f);
}

// Evaluate envelope for UI drawing (safe on render thread: uses pre-sampled LUT for Table)
inline float evalEnvVis(const EnvSpec& e, const std::array<float, kVisEnvSize>& lut,
                        float u, double sliceFrames, double absRate, float hostSr) {
    u = std::clamp(u, 0.0f, 1.0f);
    if (e.kind == EnvKind::Table) {
        const float pos = u * static_cast<float>(kVisEnvSize - 1);
        const int i0 = std::clamp(static_cast<int>(pos), 0, kVisEnvSize - 1);
        const int i1 = std::min(kVisEnvSize - 1, i0 + 1);
        const float frac = pos - static_cast<float>(i0);
        return lut[static_cast<size_t>(i0)] + frac * (lut[static_cast<size_t>(i1)] - lut[static_cast<size_t>(i0)]);
    }
    const double dStart = static_cast<double>(u) * sliceFrames;
    const double dEnd = static_cast<double>(1.0f - u) * sliceFrames;
    return std::clamp(evalEnv(e, u, dStart, dEnd, std::max(1e-4, absRate), hostSr, false), 0.0f, 1.0f);
}

// 4-point Hermite cubic interpolation over float or t_word buffers
inline float interpHermite(float ym1, float y0, float y1, float y2, float frac) {
    const float c0 = y0;
    const float c1 = 0.5f * (y1 - ym1);
    const float c2 = ym1 - 2.5f * y0 + 2.0f * y1 - 0.5f * y2;
    const float c3 = 0.5f * (y2 - ym1) + 1.5f * (y0 - y1);
    return ((c3 * frac + c2) * frac + c1) * frac + c0;
}

inline int clampOrWrapIdx(int idx, int sz, int s0, int s1, bool loop) {
    if (sz <= 0) return 0;
    if (loop && s1 > s0) {
        const int span = s1 - s0;
        int rel = (idx - s0) % span;
        if (rel < 0) rel += span;
        return std::clamp(s0 + rel, 0, sz - 1);
    }
    return std::clamp(idx, 0, sz - 1);
}

inline float sampleFloatBuf(const float* buf, int sz, double pos, int s0, int s1, bool loop) {
    if (!buf || sz <= 0) return 0.0f;
    const int i0 = static_cast<int>(std::floor(pos));
    const float frac = static_cast<float>(pos - static_cast<double>(i0));
    const float ym1 = buf[clampOrWrapIdx(i0 - 1, sz, s0, s1, loop)];
    const float y0  = buf[clampOrWrapIdx(i0,     sz, s0, s1, loop)];
    const float y1  = buf[clampOrWrapIdx(i0 + 1, sz, s0, s1, loop)];
    const float y2  = buf[clampOrWrapIdx(i0 + 2, sz, s0, s1, loop)];
    return interpHermite(ym1, y0, y1, y2, frac);
}

inline float sampleWordBuf(const t_word* vec, int sz, double pos, int s0, int s1, bool loop) {
    if (!vec || sz <= 0) return 0.0f;
    const int i0 = static_cast<int>(std::floor(pos));
    const float frac = static_cast<float>(pos - static_cast<double>(i0));
    const float ym1 = vec[clampOrWrapIdx(i0 - 1, sz, s0, s1, loop)].w_float;
    const float y0  = vec[clampOrWrapIdx(i0,     sz, s0, s1, loop)].w_float;
    const float y1  = vec[clampOrWrapIdx(i0 + 1, sz, s0, s1, loop)].w_float;
    const float y2  = vec[clampOrWrapIdx(i0 + 2, sz, s0, s1, loop)].w_float;
    return interpHermite(ym1, y0, y1, y2, frac);
}

struct Voice {
    std::atomic<bool> active{false};
    std::atomic<int> vis_clip{0};
    std::atomic<float> vis_norm{0.0f}; // 0..1 normalized playhead for thread-safe UI drawing

    VoiceId id{};
    int clip_idx = 0;
    float norm_start = 0.0f;   // 0..1 lower bound
    float norm_end = 1.0f;     // 0..1 upper bound
    double pos = 0.0;          // current sample frame in source
    float rate = 1.0f;         // signed playback speed multiplier (negative = reverse)
    float gain = 1.0f;
    bool loop = false;
    bool paused = false;
    bool releasing = false;    // 64-sample fast release when stopped or stolen
    int rel_left = 0;
    int rel_total = 64;
    uint64_t order_seq = 0;    // monotonic launch counter (identifies newest voice)
    EnvSpec env{};
    std::array<float, kVisEnvSize> vis_env_lut{};
};

// Persistent per-VoiceId memory (remembers loop_override and last trigger parameters without heap allocation)
struct VoiceMemory {
    bool used = false;
    bool has_triggered = false;
    VoiceId id{};
    int8_t loop_override = -1; // -1 = use global/clip default, 0 = off, 1 = on
    int clip_idx = 0;
    size_t total_frames = 0;
    float norm_start = 0.0f;
    float norm_end = 1.0f;
    float rate = 1.0f;
    float gain = 1.0f;
    EnvSpec env{};
    uint64_t seq = 0;
};

struct DoneEvent {
    VoiceId id{};
    int clip_idx = 0;
};

class VoicePool {
public:
    std::array<Voice, kMaxVoices> voices{};
    std::array<VoiceMemory, kMaxVoices> memory{};
    uint64_t seq_counter = 0;

    VoiceMemory* findMemory(const VoiceId& id) {
        for (auto& m : memory) {
            if (m.used && m.id == id) return &m;
        }
        return nullptr;
    }

    const VoiceMemory* findMemory(const VoiceId& id) const {
        for (const auto& m : memory) {
            if (m.used && m.id == id) return &m;
        }
        return nullptr;
    }

    VoiceMemory& getOrCreateMemory(const VoiceId& id) {
        if (auto* m = findMemory(id)) return *m;
        for (auto& m : memory) {
            if (!m.used) {
                m = VoiceMemory{};
                m.used = true;
                m.id = id;
                m.seq = ++seq_counter;
                return m;
            }
        }
        VoiceMemory* oldest = &memory[0];
        for (auto& m : memory) {
            if (m.seq < oldest->seq) oldest = &m;
        }
        *oldest = VoiceMemory{};
        oldest->used = true;
        oldest->id = id;
        oldest->seq = ++seq_counter;
        return *oldest;
    }

    // Single-producer (DSP) -> single-consumer (clock) done ring
    std::array<DoneEvent, kDoneQueueCap> done_ring{};
    std::atomic<uint32_t> done_write{0};
    std::atomic<uint32_t> done_read{0};

    void pushDone(const VoiceId& id, int clipIdx) {
        if (id.shadow) return;
        const uint32_t w = done_write.load(std::memory_order_relaxed);
        const uint32_t r = done_read.load(std::memory_order_acquire);
        if (w - r >= kDoneQueueCap) return;
        done_ring[w % kDoneQueueCap] = {id, clipIdx};
        done_write.store(w + 1, std::memory_order_release);
    }

    bool popDone(DoneEvent& out) {
        const uint32_t r = done_read.load(std::memory_order_relaxed);
        const uint32_t w = done_write.load(std::memory_order_acquire);
        if (r == w) return false;
        out = done_ring[r % kDoneQueueCap];
        done_read.store(r + 1, std::memory_order_release);
        return true;
    }

    bool anyActive() const {
        for (const auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed)) return true;
        }
        return false;
    }

    bool isVoiceActive(const VoiceId& id) const {
        for (const auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && !v.releasing && v.id == id) return true;
        }
        return false;
    }

    bool isClipActive(int clipIdx) const {
        for (const auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && !v.releasing &&
                v.vis_clip.load(std::memory_order_relaxed) == clipIdx) {
                return true;
            }
        }
        return false;
    }

    // Spawn or re-trigger a voice by unique VoiceId (moves any existing voice with same ID into a 64-sample shadow fade)
    // inlineLoop: -1 = inherit stored loop_override or defaultLoop; 0 = force off; 1 = force on
    Voice* trigger(const VoiceId& id, int clipIdx, size_t totalFrames,
                   float startNorm, float endNorm, float rate, bool defaultLoop, float gain,
                   const EnvSpec& env, int8_t inlineLoop = -1) {
        float s0 = std::clamp(startNorm, 0.0f, 1.0f);
        float s1 = std::clamp(endNorm, 0.0f, 1.0f);
        if (s0 > s1) {
            std::swap(s0, s1);
            rate = -rate;   // [0.8 0.2 1( plays backward from 0.8 to 0.2
        }
        if (s1 - s0 < 1e-6f) s1 = std::min(1.0f, s0 + 1e-4f);

        VoiceMemory& mem = getOrCreateMemory(id);
        if (inlineLoop >= 0) {
            mem.loop_override = inlineLoop;
        }
        const bool loop = (mem.loop_override >= 0) ? (mem.loop_override != 0) : defaultLoop;

        mem.has_triggered = true;
        mem.clip_idx = clipIdx;
        mem.total_frames = totalFrames;
        mem.norm_start = s0;
        mem.norm_end = s1;
        mem.rate = rate;
        mem.gain = gain;
        mem.env = env;
        mem.seq = ++seq_counter;

        // If a voice with the same ID is already playing, turn it into a short clickless shadow fade-out
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && v.id == id) {
                v.id.shadow = true;
                v.releasing = true;
                v.rel_total = 64;
                v.rel_left = 64;
            }
        }

        // Find a free slot (or steal the oldest shadow / oldest voice)
        Voice* slot = nullptr;
        for (auto& v : voices) {
            if (!v.active.load(std::memory_order_relaxed)) { slot = &v; break; }
        }
        if (!slot) {
            for (auto& v : voices) {
                if (v.id.shadow) { slot = &v; break; }
            }
        }
        if (!slot) {
            slot = &voices[0];
            for (auto& v : voices) {
                if (v.order_seq < slot->order_seq) slot = &v;
            }
        }

        const double initNorm = (rate >= 0.0f) ? static_cast<double>(s0) : static_cast<double>(s1);
        slot->id = id;
        slot->clip_idx = clipIdx;
        slot->norm_start = s0;
        slot->norm_end = s1;
        slot->pos = initNorm * static_cast<double>(totalFrames);
        slot->rate = rate;
        slot->gain = gain;
        slot->loop = loop;
        slot->paused = false;
        slot->releasing = false;
        slot->rel_left = 0;
        slot->rel_total = 64;
        slot->order_seq = ++seq_counter;
        slot->env = env;
        buildVisEnvLut(env, slot->vis_env_lut);
        slot->vis_clip.store(clipIdx, std::memory_order_relaxed);
        slot->vis_norm.store(static_cast<float>(initNorm), std::memory_order_relaxed);
        slot->active.store(true, std::memory_order_release);
        return slot;
    }

    void stopVoice(const VoiceId& id, bool immediate = false) {
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && v.id == id) {
                if (immediate) {
                    v.active.store(false, std::memory_order_release);
                } else if (!v.releasing) {
                    v.releasing = true;
                    v.rel_total = 64;
                    v.rel_left = 64;
                }
            }
        }
    }

    void stopClipVoices(int clipIdx, bool immediate = false) {
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && v.clip_idx == clipIdx) {
                if (immediate) {
                    v.active.store(false, std::memory_order_release);
                } else if (!v.releasing) {
                    v.releasing = true;
                    v.rel_total = 64;
                    v.rel_left = 64;
                }
            }
        }
    }

    void stopAll(bool immediate = false) {
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed)) {
                if (immediate) {
                    v.active.store(false, std::memory_order_release);
                } else if (!v.releasing) {
                    v.releasing = true;
                    v.rel_total = 64;
                    v.rel_left = 64;
                }
            }
        }
    }

    void setPausedAll(bool p) {
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed)) v.paused = p;
        }
    }

    bool setVoicePaused(const VoiceId& id, bool p) {
        bool hit = false;
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && !v.releasing && v.id == id) {
                v.paused = p;
                hit = true;
            }
        }
        return hit;
    }

    bool setVoiceRate(const VoiceId& id, float rate) {
        if (auto* m = findMemory(id)) m->rate = rate;
        bool hit = false;
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && !v.releasing && v.id == id) {
                v.rate = rate;
                hit = true;
            }
        }
        return hit;
    }

    bool setVoiceGain(const VoiceId& id, float gain) {
        if (auto* m = findMemory(id)) m->gain = gain;
        bool hit = false;
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && !v.releasing && v.id == id) {
                v.gain = gain;
                hit = true;
            }
        }
        return hit;
    }

    // Set per-voice loop state; if loop=true and the voice already finished, re-trigger it from history!
    // Sets *outRespawned = true and *outClipIdx = clip_idx when a finished voice is respawned.
    bool setVoiceLoop(const VoiceId& id, bool loop, size_t fallbackTotalFrames = 0,
                      bool* outRespawned = nullptr, int* outClipIdx = nullptr) {
        if (outRespawned) *outRespawned = false;
        VoiceMemory& mem = getOrCreateMemory(id);
        mem.loop_override = loop ? 1 : 0;

        bool hit = false;
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && !v.releasing && v.id == id) {
                v.loop = loop;
                hit = true;
            }
        }
        if (!hit && loop && mem.has_triggered) {
            const size_t frames = (fallbackTotalFrames > 0) ? fallbackTotalFrames : std::max<size_t>(1, mem.total_frames);
            trigger(id, mem.clip_idx, frames, mem.norm_start, mem.norm_end, mem.rate, true, mem.gain, mem.env, 1);
            if (outRespawned) *outRespawned = true;
            if (outClipIdx) *outClipIdx = mem.clip_idx;
            hit = true;
        }
        return hit;
    }

    // Apply global loop change to active voices without an explicit loop_override
    void setGlobalLoop(bool loop, bool clearOverrides = false) {
        if (clearOverrides) {
            for (auto& m : memory) {
                if (m.used) m.loop_override = -1;
            }
        }
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && !v.releasing && !v.id.shadow) {
                const auto* m = findMemory(v.id);
                if (!m || m->loop_override < 0) {
                    v.loop = loop;
                }
            }
        }
    }

    bool setVoiceEnv(const VoiceId& id, const EnvSpec& env) {
        if (auto* m = findMemory(id)) m->env = env;
        bool hit = false;
        for (auto& v : voices) {
            if (v.active.load(std::memory_order_relaxed) && !v.releasing && v.id == id) {
                v.env = env;
                buildVisEnvLut(env, v.vis_env_lut);
                hit = true;
            }
        }
        return hit;
    }
};

} // namespace poly
} // namespace gramsci
