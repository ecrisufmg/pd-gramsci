/**
 * @file gr_tube.h
 * @brief A flute-like tube with real tone holes, for gr.phys.bore~ when a gr.phys.jet~ plays it.
 *        No Pd dependency.
 *
 * The air column is cut at every hole and area step; each piece is a pair of delay lines. A hole is a
 * side branch at its junction (Keefe's model, lumped): the air in the chimney is a small compliance,
 * and the open part of the hole an acoustic mass with some resistance. Closed holes add a little
 * volume, half-open holes a larger mass, and the holes below the first open one still matter, which
 * gives cross-fingerings, half-holing and the uneven resonances that multiphonics are made of.
 * Positions are fractions of the tube, from the mouth (0) to the far end (1).
 */

#pragma once

#include "gr_phys.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace gramsci::phys {

constexpr int kToneHoles = 16;
constexpr int kToneAreas = 8;

struct ToneHoleSpec {
    bool present = false;
    double pos = 0.85;     // from the mouth
    double open = 0.0;     // 0 closed .. 1 open
    double size = 0.65;    // hole diameter / bore diameter
};

class ToneTube {
public:
    // Call once outside the audio callback: the delay lines are allocated here
    void allocate() {
        if (fwd_.empty()) {
            fwd_.resize(kSections);
            bwd_.resize(kSections);
        }
    }

    void reset() noexcept {
        for (auto& l : fwd_) l.reset();
        for (auto& l : bwd_) l.reset();
        for (auto& j : joint_) j.uL = j.uC = j.p = 0.0;
        holeOut_ = lp_ = 0.0;
    }

    // oneWay: length of the tube in samples; diameter, chimney in metres; holes[i].open is the
    // present (smoothed) opening
    void layout(double sr, double oneWay, double diameter, double chimney, const double* areas,
                int nAreas, const std::array<ToneHoleSpec, kToneHoles>& holes) noexcept {
        struct Cut {
            double pos;
            int hole;      // -1 = area step only
        };
        std::array<Cut, kSections> cuts{};
        int n = 0;
        for (int i = 0; i < kToneHoles; ++i)
            if (holes[i].present) cuts[n++] = {std::clamp(holes[i].pos, 0.02, 0.98), i};
        for (int i = 1; i < nAreas && n < kSections - 1; ++i) cuts[n++] = {static_cast<double>(i) / nAreas, -1};
        std::sort(cuts.begin(), cuts.begin() + n, [](const Cut& a, const Cut& b) { return a.pos < b.pos; });

        double last = 0.0;
        for (int s = 0; s <= n; ++s) {
            const double pos = s < n ? cuts[s].pos : 1.0;
            // a piece is at least 2 samples long (about 14 mm at 48 kHz)
            delay_[s] = std::max(2.0, (pos - last) * oneWay);
            const int a = std::clamp(static_cast<int>(0.5 * (pos + last) * nAreas), 0, std::max(0, nAreas - 1));
            area_[s] = nAreas > 0 ? std::max(0.05, areas[a]) : 1.0;
            last = pos;
        }
        if (n + 1 != sections_) {
            sections_ = n + 1;
            reset();
        }

        const double T = 1.0 / sr;
        for (int j = 0; j < n; ++j) {
            Joint& jt = joint_[j];
            const int h = cuts[j].hole;
            jt.a = jt.g = jt.gc = 0.0;
            if (h < 0) {
                jt.uL = jt.uC = 0.0;
                continue;
            }
            const double ratio = std::clamp(holes[h].size, 0.05, 1.0);       // b / a
            const double radius = 0.5 * diameter * ratio;
            const double inv = 1.0 / (ratio * ratio);
            const double compliance = ratio * ratio * chimney / 343.0;       // seconds
            jt.gc = 2.0 * compliance / T;
            const double open = std::clamp(holes[h].open, 0.0, 1.0);
            if (open > 0.001) {
                const double mass = (chimney + 1.5 * radius) / 343.0 * inv / open;
                const double loss = 0.02 + 0.01 * inv;
                jt.a = (2.0 * mass - loss * T) / (2.0 * mass + loss * T);
                jt.g = T / (2.0 * mass + loss * T);
            } else {
                jt.uL = 0.0;
            }
        }
    }

    // Reads the pieces; returns the wave arriving back at the mouth
    double read() noexcept {
        for (int s = 0; s < sections_; ++s) {
            fo_[s] = fwd_[s].read(delay_[s] - 1.0);
            bo_[s] = bwd_[s].read(delay_[s] - 1.0);
        }
        return bo_[0];
    }

    // The wave arriving at the far end (call after read)
    double farEnd() const noexcept { return fo_[sections_ - 1]; }

    // Sends `mouth` into the tube and `farBack` back from the far end
    void write(double mouth, double farBack) noexcept {
        double flow = 0.0;
        fwd_[0].push(static_cast<float>(mouth));
        for (int j = 0; j < sections_ - 1; ++j) {
            Joint& jt = joint_[j];
            const double p1 = fo_[j], p2 = bo_[j + 1];
            const double y1 = area_[j], y2 = area_[j + 1];
            const double num = 2.0 * (y1 * p1 + y2 * p2) - jt.a * jt.uL - jt.g * jt.p + jt.gc * jt.p + 0.98 * jt.uC;
            const double p = flushDenormal(num / (y1 + y2 + jt.g + jt.gc));
            jt.uL = flushDenormal(jt.a * jt.uL + jt.g * (p + jt.p));
            jt.uC = flushDenormal(jt.gc * (p - jt.p) - 0.98 * jt.uC);
            jt.p = p;
            flow += jt.uL;
            bwd_[j].push(static_cast<float>(p - p1));
            fwd_[j + 1].push(static_cast<float>(p - p2));
        }
        bwd_[sections_ - 1].push(static_cast<float>(farBack));
        // what the open holes radiate: the changes of their flow
        lp_ += 0.12 * (flow - lp_);
        holeOut_ = flow - lp_;
    }

    double holeSound() const noexcept { return holeOut_; }

private:
    static constexpr int kSections = kToneHoles + kToneAreas + 1;
    struct Joint {
        double a = 0, g = 0, gc = 0;     // coefficients of the mass and the compliance
        double uL = 0, uC = 0, p = 0;    // flows and pressure at the junction
    };
    std::vector<FracDelayLagrange3> fwd_, bwd_;
    std::array<double, kSections> delay_{}, area_{}, fo_{}, bo_{};
    std::array<Joint, kSections> joint_{};
    int sections_ = 0;
    double holeOut_ = 0, lp_ = 0;
};

}  // namespace gramsci::phys
