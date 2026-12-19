/**
 * @file gr_bass.h
 * @brief Fourth-order Linkwitz-Riley crossover for subwoofer and bass management.
 */
#pragma once

#include "m_pd.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gramsci {
namespace bass {

constexpr double kPi = 3.14159265358979323846;

// Fourth order Linkwitz-Riley filter: two identical second order Butterworth sections.
struct Crossover {
    double b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z[2][2] = {{0, 0}, {0, 0}};

    void design(bool highpass, double freq, double sr) {
        const double w = 2.0 * kPi * std::clamp(freq, 10.0, 0.45 * sr) / sr;
        const double c = std::cos(w), alpha = std::sin(w) / std::sqrt(2.0), a0 = 1.0 + alpha;
        b0 = (highpass ? 1.0 + c : 1.0 - c) / 2.0 / a0;
        b1 = (highpass ? -(1.0 + c) : 1.0 - c) / a0;
        b2 = b0;
        a1 = -2.0 * c / a0;
        a2 = (1.0 - alpha) / a0;
    }

    void reset() { std::memset(z, 0, sizeof(z)); }

    void process(t_sample* x, int n) {
        for (auto& s : z) {
            for (int i = 0; i < n; ++i) {
                const double in = x[i];
                const double out = b0 * in + s[0];
                s[0] = b1 * in - a1 * out + s[1];
                s[1] = b2 * in - a2 * out;
                x[i] = static_cast<t_sample>(out);
            }
            if (std::fabs(s[0]) < 1e-18) s[0] = 0.0;
            if (std::fabs(s[1]) < 1e-18) s[1] = 0.0;
        }
    }
};

}  // namespace bass
}  // namespace gramsci
