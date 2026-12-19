/**
 * @file gr_pitchcolor.h
 * @brief Color schemes that map a frequency to a color through its pitch class, shared by the objects that draw
 *        partials, notes or bins (gr.spec.partials.delay~, gr.amb.spec.partials.delay~ and, later, others).
 *
 * The pitch class is continuous: 0 is C, 12 comes back to C, so a partial that is 30 cents sharp has a color a little
 * past its note and the beating between two close partials shows as a drift of hue. The reference is A4 (`a4`).
 *
 * Schemes (the list is meant to grow; keep the numbers, they are stored in patches):
 *   hue     0  chromatic wheel: C at 0 degrees of hue, one twelfth of the wheel per semitone
 *   fifths  1  the wheel is the circle of fifths: notes a fifth apart are neighbours in color
 *   mono    2  no pitch color: every partial has the accent color of the object
 *
 * Usage:
 *   Color c = pitchcolor::color(freq, 442.0f, pitchcolor::kHue, dark);
 *   int s = pitchcolor::parse("fifths", pitchcolor::kHue);
 */
#ifndef GR_PITCHCOLOR_H
#define GR_PITCHCOLOR_H

#include "gramsci.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace gramsci {
namespace pitchcolor {

enum Scheme { kHue = 0, kFifths = 1, kMono = 2, kCount = 3 };

inline const char* name(int scheme) {
    switch (scheme) {
        case kFifths: return "fifths";
        case kMono: return "mono";
        default: return "hue";
    }
}

inline int parse(const std::string& s, int fallback) {
    if (s == "hue" || s == "chromatic") return kHue;
    if (s == "fifths") return kFifths;
    if (s == "mono" || s == "off") return kMono;
    return fallback;
}

// 0 .. 12 (exclusive), 0 = C; continuous
inline float pitchClass(float freq, float a4 = 440.0f) {
    const float semis = 12.0f * std::log2(std::max(freq, 1.0f) / std::max(a4, 1.0f)) + 9.0f;   // A is 9 semitones above C
    float pc = std::fmod(semis, 12.0f);
    if (pc < 0.0f) pc += 12.0f;
    return pc;
}

// hue 0..1 of a pitch class under a scheme
inline float hue(float pc, int scheme) {
    if (scheme == kFifths) {
        float f = std::fmod(pc * 7.0f, 12.0f);
        if (f < 0.0f) f += 12.0f;
        return f / 12.0f;
    }
    return pc / 12.0f;
}

inline Color color(float freq, float a4, int scheme, bool dark, float alpha = 1.0f, const Color& mono = Color(111, 143, 224)) {
    if (scheme == kMono) return mono.withAlpha(alpha);
    const float h = hue(pitchClass(freq, a4), scheme);
    return dark ? Color::fromHSB(h, 0.72f, 0.97f, alpha) : Color::fromHSB(h, 0.85f, 0.78f, alpha);
}

}  // namespace pitchcolor
}  // namespace gramsci

#endif
