/**
 * @file gr_ramp.h
 * @brief A value that moves to a target along an easing curve, advanced block by block. No allocation.
 */
#ifndef GR_RAMP_H
#define GR_RAMP_H

#include "gr_amb.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gramsci {

struct ParamRamp {
    float cur = 0.0f;
    float start = 0.0f;
    float target = 0.0f;
    int64_t pos = 0;
    int64_t dur = 0;
    amb::EaseSpec ease{};
    bool active = false;

    void setImmediate(float v) {
        cur = start = target = v;
        pos = dur = 0;
        active = false;
    }

    void startRamp(float dst, float timeMs, double sr, const amb::EaseSpec& spec) {
        if (!(timeMs > 0.0f) || !(sr > 0.0)) {
            setImmediate(dst);
            return;
        }
        start = cur;
        target = dst;
        pos = 0;
        dur = std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(timeMs) * 0.001 * sr)));
        ease = spec;
        active = true;
    }

    void stop() {
        start = target = cur;
        pos = dur = 0;
        active = false;
    }

    bool step(int nSamples) {
        if (!active) return false;
        pos += nSamples;
        if (pos >= dur) {
            cur = target;
            pos = dur = 0;
            active = false;
            return true;
        }
        const float t = static_cast<float>(static_cast<double>(pos) / static_cast<double>(dur));
        const float e = amb::evalEase(t, ease);
        cur = start + (target - start) * e;
        return true;
    }
};

}  // namespace gramsci

#endif
