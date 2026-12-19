/**
 * @file gr_jet_link.h
 * @brief What travels in the patch cord from gr.phys.jet~ to a resonator.
 *
 * The jet and the resonator act on each other at every sample, and a patch cord only goes one way.
 * So the cord carries the description of the player (breath and embouchure) as a multichannel
 * signal, and the resonator computes the jet against its own returning wave. All channels are
 * scaled down to inaudible values, so that a cord patched by mistake into a loudspeaker is silent.
 * Channel 0 is a constant tag: a resonator only accepts the link when it finds it (two jets summed
 * in one inlet, or a gain in the cord, break the tag).
 */

#pragma once

#include <m_pd.h>

namespace gramsci::phys::wind::jetlink {

enum Channel { kTagChannel, kBreath, kJet, kOffset, kGain, kNoise, kCutoff, kMouth, kChannels };

constexpr float kScale = 1e-20f;
constexpr float kTag = 1971.0f * kScale;

inline void write(t_sample* out, int n, Channel c, int i, double v) noexcept {
    out[c * n + i] = static_cast<t_sample>(static_cast<float>(v) * kScale);
}

inline double read(const t_sample* in, int n, Channel c, int i) noexcept {
    return static_cast<double>(static_cast<float>(in[c * n + i]) / kScale);
}

inline bool present(const t_sample* in, int chans, int n) noexcept {
    return chans == kChannels && static_cast<float>(in[0]) == kTag && static_cast<float>(in[n - 1]) == kTag;
}

}  // namespace gramsci::phys::wind::jetlink
