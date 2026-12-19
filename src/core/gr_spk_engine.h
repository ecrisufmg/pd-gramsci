/**
 * @file gr_spk_engine.h
 * @brief Speaker-feed gains for one source at a time (VBAP 2D/3D, DBAP, pairwise ring), from a speaker list.
 *        No GUI and no Pd calls. gains() does not allocate, so it may be called per grain; rebuild() does
 *        (triangulation), and is meant for the thread of the messages.
 */
#ifndef GR_SPK_ENGINE_H
#define GR_SPK_ENGINE_H

#include "gr_panlaw.h"
#include "gr_spk.h"

#include <algorithm>
#include <array>
#include <set>
#include <string>
#include <vector>

namespace gramsci {
namespace spkengine {

enum class Law { Dbap = 0, Vbap = 1, Pair = 2 };
enum class Dim { Auto = 0, Dim2D = 1, Dim3D = 2 };

inline bool parseLaw(const std::string& s, Law& out) {
    if (s == "dbap") { out = Law::Dbap; return true; }
    if (s == "vbap") { out = Law::Vbap; return true; }
    if (s == "pair") { out = Law::Pair; return true; }
    return false;
}

inline const char* lawName(Law l) { return l == Law::Vbap ? "vbap" : l == Law::Pair ? "pair" : "dbap"; }

struct Engine {
    // parameters
    Law law = Law::Vbap;
    Dim dim = Dim::Auto;
    float rolloff_db = 6.0f;
    float blur = 0.1f;
    float att_db = 6.0f;

    // speakers (set, then call rebuild())
    std::vector<spk::Speaker> speakers;
    std::vector<int> route;                  // one output channel per real speaker, or empty

    // cache, read by gains()
    int real_count = 0;
    std::array<int, panlaw::kMaxSpeakers> spk_ch{};
    std::array<spk::Vec3f, panlaw::kMaxSpeakers> spk_pts{};
    std::array<float, panlaw::kMaxSpeakers> spk_weight{};
    panlaw::Circle circle2d;
    panlaw::VbapHull hull3d;
    bool use_3d = false;
    bool fallback = false;                   // 3D VBAP asked for but the triangulation failed: DBAP is used
    int outputs = 1;                         // highest output channel + 1

    // Output channel of each real speaker: a fixed channel of the speaker, else the route, else the next free one
    std::vector<int> resolveChannels(int maxChannels = 256) const {
        std::vector<const spk::Speaker*> real;
        for (const auto& s : speakers)
            if (!s.imaginary) real.push_back(&s);
        const int nr = static_cast<int>(real.size());
        std::vector<int> out(static_cast<size_t>(nr), 0);
        if (static_cast<int>(route.size()) == nr) {
            for (int i = 0; i < nr; ++i) out[static_cast<size_t>(i)] = std::clamp(route[static_cast<size_t>(i)], 0, maxChannels - 1);
            return out;
        }
        std::set<int> taken;
        for (int i = 0; i < nr; ++i)
            if (real[static_cast<size_t>(i)]->channel >= 0) taken.insert(real[static_cast<size_t>(i)]->channel);
        int nextFree = 0;
        for (int i = 0; i < nr; ++i) {
            const int fixed = real[static_cast<size_t>(i)]->channel;
            if (fixed >= 0) {
                out[static_cast<size_t>(i)] = fixed;
            } else {
                while (taken.count(nextFree)) ++nextFree;
                out[static_cast<size_t>(i)] = nextFree;
                taken.insert(nextFree++);
            }
        }
        return out;
    }

    void rebuild() {
        const auto chans = resolveChannels();
        int rc = 0;
        bool hasImag = false, hasElev = false;
        for (const auto& s : speakers) {
            if (s.imaginary) { hasImag = true; continue; }
            if (rc >= panlaw::kMaxSpeakers) break;
            if (std::abs(s.el) > spk::kPlaneElevation) hasElev = true;
            spk_ch[static_cast<size_t>(rc)] = chans[static_cast<size_t>(rc)];
            spk_pts[static_cast<size_t>(rc)] = spk::toWorld(s.az, s.el, s.r);
            spk_weight[static_cast<size_t>(rc)] = std::max(0.0f, s.weight);
            ++rc;
        }
        real_count = rc;
        int maxCh = 0;
        for (int i = 0; i < rc; ++i) maxCh = std::max(maxCh, spk_ch[static_cast<size_t>(i)]);
        outputs = std::max(1, rc > 0 ? maxCh + 1 : 1);

        if (dim == Dim::Dim3D) use_3d = true;
        else if (dim == Dim::Dim2D) use_3d = false;
        else use_3d = hasImag || hasElev;

        circle2d.clear();
        for (int i = 0, k = 0; k < static_cast<int>(speakers.size()) && i < rc; ++k) {
            const auto& s = speakers[static_cast<size_t>(k)];
            if (s.imaginary) continue;
            if (std::abs(s.el) <= spk::kPlaneElevation) circle2d.add(s.az, i);
            ++i;
        }
        if (circle2d.n == 0 && rc > 0) {
            for (int i = 0, k = 0; k < static_cast<int>(speakers.size()) && i < rc; ++k) {
                const auto& s = speakers[static_cast<size_t>(k)];
                if (s.imaginary) continue;
                circle2d.add(s.az, i++);
            }
        }
        circle2d.sort();

        hull3d = {};
        if (use_3d && law == Law::Vbap) panlaw::rebuildHull(speakers, hull3d);
        fallback = use_3d && law == Law::Vbap && (!hull3d.valid || hull3d.hull.realCount != real_count);
    }

    // Gains of the real speakers (real_count values) for a source at az, el, rho; does not allocate
    void gains(float az, float el, float rho, float spread, float* out) const {
        const int m = real_count;
        if (m <= 0) return;
        const float spr = std::clamp(spread, 0.0f, 1.0f);
        const float r = std::max(0.0f, rho);
        auto dbap = [&]() {
            const spk::Vec3f p = spk::toWorld(az, el, r);
            const float att = panlaw::distanceGain(r, att_db);
            panlaw::dbap3D(spk_pts.data(), spk_weight.data(), m, p, static_cast<double>(rolloff_db),
                           static_cast<double>(blur) + spr, att, out);
        };
        if (law == Law::Dbap) {
            dbap();
        } else if (use_3d && law == Law::Vbap) {
            const spk::Source src{az, el, r, spr, "", true};
            if (!panlaw::vbap3D(src, hull3d, m, att_db, out)) dbap();
        } else {
            panlaw::ring(circle2d, law == Law::Vbap, az, spr, r, m, out);
            const float att = panlaw::distanceGain(r, att_db);
            if (att != 1.0f)
                for (int i = 0; i < m; ++i) out[i] *= att;
        }
    }
};

}  // namespace spkengine
}  // namespace gramsci

#endif
