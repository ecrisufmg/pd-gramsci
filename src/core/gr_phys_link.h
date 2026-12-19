/**
 * @file gr_phys_link.h
 * @brief Pure C++17 physical link protocol for sub-block coupled modules.
 *
 * Generalizes gr_jet_link.h without Pd dependencies (no m_pd.h).
 * A multichannel audio cord carries a typed exciter/generator/mediator state
 * scaled by kScale (1e-20f), so accidental connection to a loudspeaker is silent.
 * Supports two-slot crossfading (kTypeA -> kTypeB with kXfade in [0, 1]) so a
 * unified generator or mediator can switch models smoothly with zero extra DSP
 * cost outside transitions.
 */

#pragma once

#include <cmath>
#include <cstdint>

namespace gramsci::phys::link {

enum class SourceKind : int {
    None = 0,
    Jet = 1,
    SingleReed = 2,
    DoubleReed = 3,
    FreeReed = 4,
    Lip = 5,
    Vocal = 6,
    Bow = 7,
    Hammer = 8,
    Plectrum = 9,
    Contact = 10,
};

enum Channel : int {
    kTagChannel = 0,
    kTypeA,
    kTypeB,
    kXfade,
    kDrive,      // primary energy / pressure / velocity
    kParam1,     // embouchure / stiffness / bow force
    kParam2,     // offset / damping / position
    kParam3,     // gain / thickness / breaking force
    kParam4,     // noise / hysteresis / rosin
    kParam5,     // cutoff / brightness / auxiliary
    kChannels
};

constexpr float kScale = 1e-20f;
constexpr float kTag = 2026.0f * kScale;

template <typename Sample>
inline void write(Sample* out, int n, Channel c, int i, double v) noexcept {
    out[c * n + i] = static_cast<Sample>(static_cast<float>(v) * kScale);
}

template <typename Sample>
inline double read(const Sample* in, int n, Channel c, int i) noexcept {
    return static_cast<double>(static_cast<float>(in[c * n + i]) / kScale);
}

template <typename Sample>
inline bool present(const Sample* in, int chans, int n) noexcept {
    return chans == kChannels && n > 0 &&
           static_cast<float>(in[0]) == kTag &&
           static_cast<float>(in[n - 1]) == kTag;
}

template <typename Sample>
inline SourceKind readKind(const Sample* in, int n, Channel slot, int i) noexcept {
    const int k = static_cast<int>(std::lround(read(in, n, slot, i)));
    if (k < static_cast<int>(SourceKind::None) || k > static_cast<int>(SourceKind::Contact)) {
        return SourceKind::None;
    }
    return static_cast<SourceKind>(k);
}

/**
 * Lightweight two-slot lazy crossfade helper for unified gr.phys.* objects.
 * In steady state (activeSlot() != -1 and !transitioning()), only 1 slot runs.
 */
struct TwoSlotXfade {
    int current = 0;          // 0 or 1
    double pos = 0.0;         // 0.0 = slot 0, 1.0 = slot 1
    double step = 0.0;        // increment per sample during transition
    bool active = false;

    void triggerTo(int targetSlot, double xfadeMs, double sampleRate) noexcept {
        if (targetSlot == current && !active) return;
        const double samples = (xfadeMs > 0.0 && sampleRate > 0.0)
                                   ? (xfadeMs * 0.001 * sampleRate)
                                   : 1.0;
        const double s = 1.0 / (samples < 1.0 ? 1.0 : samples);
        current = targetSlot ? 1 : 0;
        step = (current == 1) ? s : -s;
        active = true;
    }

    // Returns {gainSlot0, gainSlot1}; advances state by 1 sample.
    inline void nextGains(float& g0, float& g1) noexcept {
        if (!active) {
            g0 = (current == 0) ? 1.0f : 0.0f;
            g1 = (current == 1) ? 1.0f : 0.0f;
            return;
        }
        pos += step;
        if (pos <= 0.0) {
            pos = 0.0;
            active = false;
            g0 = 1.0f;
            g1 = 0.0f;
            return;
        }
        if (pos >= 1.0) {
            pos = 1.0;
            active = false;
            g0 = 0.0f;
            g1 = 1.0f;
            return;
        }
        // Equal-power crossfade
        constexpr double kHalfPi = 1.57079632679489661923;
        g0 = static_cast<float>(std::cos(pos * kHalfPi));
        g1 = static_cast<float>(std::sin(pos * kHalfPi));
    }

    inline bool runSlot0() const noexcept { return active || current == 0; }
    inline bool runSlot1() const noexcept { return active || current == 1; }
};

}  // namespace gramsci::phys::link
