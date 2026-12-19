/**
 * @file gr_easing.h
 * @brief Shared easing curve evaluator for gr.slider, gr.rslider, gr.numbox, gr.line and gr.line~.
 */
#ifndef GR_EASING_H
#define GR_EASING_H

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

namespace gramsci {

struct Easing {
    static constexpr float PI = 3.14159265358979323846f;

    static float evaluate(float t, const std::string& rawMode, float p1 = 0.0f, float p2 = 0.0f) {
        t = std::clamp(t, 0.0f, 1.0f);
        if (rawMode.empty() || rawMode == "linear" || rawMode == "line") return t;

        std::string mode = rawMode;
        const size_t sp = rawMode.find_first_of(" \t");
        if (sp != std::string::npos) {
            mode = rawMode.substr(0, sp);
            if (p1 == 0.0f && p2 == 0.0f) {
                const char* cur = rawMode.c_str() + sp;
                char* next = nullptr;
                const float v1 = std::strtof(cur, &next);
                if (next != cur) {
                    p1 = v1;
                    cur = next;
                    const float v2 = std::strtof(cur, &next);
                    if (next != cur) p2 = v2;
                }
            }
            if (mode.empty() || mode == "linear" || mode == "line") return t;
        }

        char* endptr = nullptr;
        float num = std::strtof(mode.c_str(), &endptr);
        if (endptr != mode.c_str() && *endptr == '\0') {
            if (num == 0.0f) return t;
            if (num > 0.0f) return std::pow(t, num);
            return 1.0f - std::pow(1.0f - t, std::fabs(num));
        }

        if (mode == "sine-in")    return 1.0f - std::cos((t * PI) * 0.5f);
        if (mode == "sine-out")   return std::sin((t * PI) * 0.5f);
        if (mode == "sine-inout") return -(std::cos(PI * t) - 1.0f) * 0.5f;

        if (mode == "quad-in")    return t * t;
        if (mode == "quad-out")   return 1.0f - (1.0f - t) * (1.0f - t);
        if (mode == "quad-inout") return t < 0.5f ? 2.0f * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 2.0f) * 0.5f;

        if (mode == "cubic-in")    return t * t * t;
        if (mode == "cubic-out")   return 1.0f - std::pow(1.0f - t, 3.0f);
        if (mode == "cubic-inout") return t < 0.5f ? 4.0f * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f;

        if (mode == "quart-in")    return t * t * t * t;
        if (mode == "quart-out")   return 1.0f - std::pow(1.0f - t, 4.0f);
        if (mode == "quart-inout") return t < 0.5f ? 8.0f * t * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 4.0f) * 0.5f;

        if (mode == "quint-in")    return std::pow(t, 5.0f);
        if (mode == "quint-out")   return 1.0f - std::pow(1.0f - t, 5.0f);
        if (mode == "quint-inout") return t < 0.5f ? 16.0f * std::pow(t, 5.0f) : 1.0f - std::pow(-2.0f * t + 2.0f, 5.0f) * 0.5f;

        if (mode == "expo-in")    return t == 0.0f ? 0.0f : std::pow(2.0f, 10.0f * t - 10.0f);
        if (mode == "expo-out")   return t == 1.0f ? 1.0f : 1.0f - std::pow(2.0f, -10.0f * t);
        if (mode == "expo-inout") {
            if (t == 0.0f || t == 1.0f) return t;
            return t < 0.5f ? std::pow(2.0f, 20.0f * t - 10.0f) * 0.5f
                            : (2.0f - std::pow(2.0f, -20.0f * t + 10.0f)) * 0.5f;
        }

        if (mode == "circ-in")    return 1.0f - std::sqrt(1.0f - t * t);
        if (mode == "circ-out")   return std::sqrt(1.0f - std::pow(t - 1.0f, 2.0f));
        if (mode == "circ-inout") {
            return t < 0.5f ? (1.0f - std::sqrt(1.0f - std::pow(2.0f * t, 2.0f))) * 0.5f
                            : (std::sqrt(1.0f - std::pow(-2.0f * t + 2.0f, 2.0f)) + 1.0f) * 0.5f;
        }

        if (mode == "back-in") {
            float c1 = (p1 != 0.0f) ? p1 : 1.70158f;
            float c3 = c1 + 1.0f;
            return c3 * t * t * t - c1 * t * t;
        }
        if (mode == "back-out") {
            float c1 = (p1 != 0.0f) ? p1 : 1.70158f;
            float c3 = c1 + 1.0f;
            return 1.0f + c3 * std::pow(t - 1.0f, 3.0f) + c1 * std::pow(t - 1.0f, 2.0f);
        }
        if (mode == "elastic-out") {
            if (t == 0.0f || t == 1.0f) return t;
            float a = (p1 >= 1.0f) ? p1 : 1.0f;
            float p = (p2 > 0.0f) ? p2 : 0.3f;
            float s = p / (2.0f * PI) * std::asin(1.0f / a);
            return a * std::pow(2.0f, -10.0f * t) * std::sin((t - s) * (2.0f * PI) / p) + 1.0f;
        }
        if (mode == "bounce-out") {
            const float n1 = 7.5625f;
            const float d1 = 2.75f;
            if (t < 1.0f / d1) return n1 * t * t;
            if (t < 2.0f / d1) { t -= 1.5f / d1; return n1 * t * t + 0.75f; }
            if (t < 2.5f / d1) { t -= 2.25f / d1; return n1 * t * t + 0.9375f; }
            t -= 2.625f / d1;
            return n1 * t * t + 0.984375f;
        }
        if (mode == "bounce-in")  return 1.0f - evaluate(1.0f - t, "bounce-out", p1, p2);
        if (mode == "hann")       return 0.5f * (1.0f - std::cos(PI * t));
        return t;
    }
};

} // namespace gramsci

#endif
