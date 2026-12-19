/**
 * @file gr_gate.h
 * @brief Mute of a multichannel processor: a one block fade, and then nothing is computed. No GUI.
 */

#pragma once

#include "m_pd.h"

#include <cstring>

namespace gramsci {

struct Gate {
    bool mute = false;
    float level = 1.0f;                  // gain at the end of the last block

    // atOnce: there is no audio running, so there is nothing to fade
    void set(bool on, bool atOnce) {
        mute = on;
        if (atOnce) level = on ? 0.0f : 1.0f;
    }

    bool closed() const { return mute && level == 0.0f; }

    // At the start of the perform routine: true when muted (the outputs are zeroed and the work can be skipped)
    bool skip(t_sample* const* out, int count, int n) const {
        if (!closed()) return false;
        for (int c = 0; c < count; ++c) std::memset(out[c], 0, static_cast<size_t>(n) * sizeof(t_sample));
        return true;
    }

    // At the end of the perform routine: the fade towards the present state
    void apply(t_sample* const* out, int count, int n) {
        const float target = mute ? 0.0f : 1.0f;
        if (level == target) return;
        const float step = (target - level) / static_cast<float>(n);
        for (int c = 0; c < count; ++c) {
            float g = level;
            for (int i = 0; i < n; ++i) {
                g += step;
                out[c][i] *= g;
            }
        }
        level = target;
    }
};

}  // namespace gramsci
