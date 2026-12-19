/**
 * @file spat_3d.cpp
 * @brief gr.spat.3d: 3D spherical spatializer for multiple sources over loudspeaker arrays (control only)
 *
 * Outlet 0 carries source positions (`pos <i> <az> <el> <rho>`, `xyz` with `@output xyz`, or `pos`/`spread`/`active`
 * with `@output engine`), outlet 1 the gain of each real speaker for each source (DBAP or spherical VBAP) and outlet 2
 * selection, count, camera, fallback and dump messages. The reference speakers come from a layout, from messages or from
 * [gr.spat.speakers].
 */

#include "gramsci.hpp"
#include "gr_scene.h"
#include "gr_sphere.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

namespace plane = gramsci::plane;
namespace sphere = gramsci::sphere;

constexpr int kMaxSources = 1024;
constexpr int kTrail = 48, kMaxTrail = 1000;      // trail points per source: default and limit
constexpr float kMinExtent = 0.5f, kMaxExtent = sphere::kMaxRadius;

enum class Law { Dbap = 0, Vbap = 1 };
const char* const kLawNames[2] = {"dbap", "vbap"};
enum class OutputMode { Polar = 0, Xyz = 1, Engine = 2 };

}  // namespace

class GrSpat3d : public gramsci::Object<GrSpat3d> {
public:
    using Color = gramsci::Color;
    using Graphics = gramsci::Graphics;
    using Src3D = sphere::Src3D;
    using Spk3D = sphere::Spk3D;

    enum OutletIdx { OutPos = 0, OutGains = 1, OutInfo = 2 };
    enum class Drag { None, Source, Orbit, Spread, FieldA, FieldB, FieldR, Zoom };
    enum Item { BandPrev, Readout, BandNext, FieldA, FieldB, FieldR, LawName, Add, Remove };

    std::vector<Src3D> src;
    std::vector<Spk3D> spk;
    std::vector<Src3D> initial_src;
    std::vector<Spk3D> initial_spk;
    std::string initial_layout;
    std::vector<std::deque<sphere::TrailPt>> trails;
    sphere::VbapHull hull;
    bool hull_dirty = true;           // the triangulation is only rebuilt when VBAP needs it
    bool vbap_fallback = false;       // true when VBAP could not triangulate and fell back to DBAP
    bool fallback_warned = false;
    std::vector<int> spk_route;       // optional output channel routing (from gr.spat.speakers / route msg)
    std::string spk_layout = "5.1.4"; // name of the speaker layout in use, or "custom"

    int selected = 0;
    Law law = Law::Dbap;
    float rolloff = 6.0f;
    float blur = 0.1f;
    float att = 0.0f;
    OutputMode out_mode = OutputMode::Polar;
    bool xyzOut() const { return out_mode == OutputMode::Xyz; }
    float extent = 1.25f;
    float initial_extent = 1.25f;
    bool zoom_slider = false;
    plane::ZoomSlider zoom;
    bool show_trail = false;
    int trail_len = kTrail;
    bool show_rings = true;           // distance rings outside the sphere (extent >= 2)
    bool show_levels = true;
    bool show_droplines = true;
    bool show_spokes = false;
    bool show_head = true;
    bool show_labels = true;
    bool show_particles = true;
    bool show_src = true;                                // draw the sources (they keep working when hidden)
    bool show_spk = false;                               // draw the loudspeakers (they keep working when hidden)
    int pcolor_by = 0, psize_by = 0;                     // gramsci::scene::PAttr: what the grains' colour and size follow
    float pscale = 1.0f;                                 // size of the particles
    float fps = 30.0f;

    sphere::Camera cam;
    plane::Style st;
    std::string declared_src, declared_spk;

    Drag drag = Drag::None;
    Src3D drag_start{};
    int drag_index = -1;
    float press_x = 0.0f, press_y = 0.0f;
    float cam_yaw0 = 0.0f, cam_pitch0 = 0.0f;
    bool constrain = false;
    bool alt_drag = false;
    int hover_idx = -1;
    bool hover_edge = false;
    plane::ClickTimer clicks;

    t_clock* output_clock = nullptr;
    int pending_clear = 0;

    gramsci::scene::Client scene_;
    gramsci::scene::LinkSync link_sync_;
    std::unordered_map<std::string, std::vector<gramsci::scene::Particle>> scene_particles_;
    bool spk_explicit_ = false;
    bool src_explicit_ = false;
    bool restored_keep_ = false;
    bool spk_rejected_warned = false;
    std::string pending_scene_;
    bool scene_pending_ = false;

    ~GrSpat3d() {
        link_sync_.stop();
        scene_.shutdown();
        if (output_clock) clock_free(output_clock);
    }

    void initScene(const std::string& initialScene) {
        gramsci::scene::Callbacks cb;
        cb.getSpeakersPrio = [this]() -> int {
            if (restored_keep_) return gramsci::scene::PrioKeep;
            return spk_explicit_ ? gramsci::scene::PrioExplicit : gramsci::scene::PrioDefault;
        };
        cb.getSourcesPrio = [this]() -> int {
            if (restored_keep_) return gramsci::scene::PrioKeep;
            return src_explicit_ ? gramsci::scene::PrioExplicit : gramsci::scene::PrioDefault;
        };
        cb.getSpeakers = [this](std::vector<gramsci::spk::Speaker>& out, float& unit, int& subCh) {
            out = spk;
            int ch = 0;
            for (auto& s : out) {
                if (!s.imaginary && ch < static_cast<int>(spk_route.size())) s.channel = spk_route[static_cast<size_t>(ch++)];
            }
            unit = 1.0f;
            subCh = -1;
        };
        cb.getSources = [this](std::vector<gramsci::spk::Source>& out) { out = src; };
        cb.onSpkFull = [this](const std::vector<gramsci::spk::Speaker>& list, float, int) {
            if (list.empty()) return;
            spk = list;
            spk_layout = "custom";
            spk_route.clear();
            bool anyCh = false;
            for (const auto& s : spk) if (!s.imaginary && s.channel >= 0) anyCh = true;
            if (anyCh) {
                for (const auto& s : spk) if (!s.imaginary) spk_route.push_back(std::max(0, s.channel));
            }
            hull_dirty = true;
            fallback_warned = false;
            redraw();
            updateVbapStatus(false);
        };
        cb.onSpkOne = [this](int idx, const gramsci::spk::Speaker& sp) {
            if (idx < 0 || idx >= static_cast<int>(spk.size())) return;
            spk[static_cast<size_t>(idx)] = sp;
            spk_layout = "custom";
            hull_dirty = true;
            fallback_warned = false;
            redraw();
            updateVbapStatus(false);
        };
        cb.onSrcFull = [this](const std::vector<gramsci::spk::Source>& list) {
            if (list.empty()) return;
            if (src.size() > list.size()) {
                for (size_t i = 0; i < list.size(); ++i) src[i] = list[i];
                trails.resize(src.size());
                for (size_t i = 0; i < list.size(); ++i) trails[i].clear();
            } else {
                src = list;
                trails.assign(src.size(), {});
            }
            if (!isActive(selected)) {
                const int fa = firstActive();
                selected = fa >= 0 ? fa : 0;
            }
            redraw();
        };
        cb.onSrcOne = [this](int idx, float az, float el, float r, float spread, bool active, float, const std::string&) {
            if (idx < 0 || idx >= kMaxSources) return;
            if (idx >= count()) {
                src.resize(static_cast<size_t>(idx + 1));
                trails.resize(src.size());
            }
            auto& d = src[static_cast<size_t>(idx)];
            d.az = az;
            d.el = el;
            d.r = r;
            d.spread = spread;
            d.active = active;
            if (active) pushTrail(idx);
            else if (static_cast<size_t>(idx) < trails.size()) trails[static_cast<size_t>(idx)].clear();
            if (!isActive(selected)) {
                const int fa = firstActive();
                if (fa >= 0) selected = fa;
            }
            redraw();
        };
        cb.onSrcActive = [this](int idx, bool active) {
            if (idx < 0 || idx >= count()) return;
            src[static_cast<size_t>(idx)].active = active;
            if (!active && static_cast<size_t>(idx) < trails.size()) trails[static_cast<size_t>(idx)].clear();
            if (!isActive(selected)) {
                const int fa = firstActive();
                if (fa >= 0) selected = fa;
            }
            redraw();
        };
        cb.onSrcCount = [this](int n) {
            n = std::clamp(n, 1, kMaxSources);
            src.resize(static_cast<size_t>(n));
            trails.resize(src.size());
            if (!isActive(selected)) {
                const int fa = firstActive();
                selected = fa >= 0 ? fa : 0;
            }
            redraw();
        };
        cb.onParticles = [this](const std::string& key, const std::vector<gramsci::scene::Particle>& list) {
            if (list.empty()) scene_particles_.erase(key);
            else scene_particles_[key] = list;
            redraw();
        };
        scene_.init(gramsci::scene::Role::View3D, std::move(cb));
        if (!initialScene.empty()) scene_.setScene(initialScene, hdr.canvas, true);
    }

    void onTheme(const gramsci::theme::Theme& t) { st.theme(t); }
    void redraw() { repaint(gramsci::LAYER_MAIN); }

    // ------------------------------------------------------------------ setup
    // <sources> <speakers>: the second argument is the size of a ring, or a layout name
    void setup(const gramsci::ArgParser& p) {
        int ns = static_cast<int>(p.getPositionalFloat(0, 1.0f));
        ns = static_cast<int>(p.getFloat("sources", static_cast<float>(ns)));
        src = sphere::sourceRing(std::clamp(ns, 1, kMaxSources), ns <= 1 ? 20.0f : 0.0f, 1.0f);

        sphere::layoutByName("5.1.4", spk, &spk_layout);
        if (p.positionalCount() > 1) {
            const std::string word = sphere::layoutWord(p.positional()[1]);
            const int n = static_cast<int>(p.getPositionalFloat(1, 0.0f));
            if (!applyLayoutWord(word) && n > 0) {
                spk = sphere::speakerRing(n, 180.0f / static_cast<float>(std::min(n, 64)));
                spk_layout = "custom";
            }
        }

        const auto lay = p.getValues("layout");
        if (!lay.empty() && !applyLayoutWord(sphere::layoutWord(lay[0])))
            pd_error(this, "gr.spat.3d: unknown layout '%s'", lay[0].raw.c_str());
        const auto sp3 = p.getValues("speakers3d");
        if (!sp3.empty()) parseSpeakers(sp3, true);
        const auto sp2 = p.getValues("speakers");
        if (!sp2.empty()) parseSpeakers(sp2, false);
        const auto stSrc = p.getValues("sources3d srcpos positions");
        if (!stSrc.empty()) parseSources(stSrc);

        const std::string l = p.getString("law", "dbap");
        for (int i = 0; i < 2; ++i)
            if (l == kLawNames[i]) law = static_cast<Law>(i);
        rolloff = std::clamp(p.getFloat("rolloff", rolloff), 0.0f, 48.0f);
        blur = std::clamp(p.getFloat("blur", blur), 0.0f, 4.0f);
        att = std::clamp(p.getFloat("att", att), 0.0f, 48.0f);
        const std::string om = p.getString("output coords mode", "polar");
        out_mode = om == "xyz" ? OutputMode::Xyz : om == "engine" ? OutputMode::Engine : OutputMode::Polar;
        extent = std::clamp(p.getFloat("extent", extent), kMinExtent, kMaxExtent);
        initial_extent = extent;
        zoom_slider = p.getBool("zoomslider", false);
        show_trail = p.getBool("trail", false);
        trail_len = std::clamp(static_cast<int>(p.getFloat("traillen", static_cast<float>(kTrail))), 2, kMaxTrail);
        show_rings = p.getBool("rings", true);
        show_levels = p.getBool("levels", true);
        show_droplines = p.getBool("droplines", true);
        show_spokes = p.getBool("spokes", false);
        show_head = p.getBool("head", true);
        show_labels = p.getBool("labels", true);
        show_particles = p.getBool("particles", true);
        show_spk = p.getBool("showspk", false);
        show_src = p.getBool("showsrc", true);
        pscale = std::clamp(p.getFloat("pscale", 1.0f), 0.2f, 8.0f);
        {
            const auto pc = p.getValues("pcolor"), ps = p.getValues("psize");
            auto attr = [&](const std::vector<gramsci::AtomValue>& v) {
                if (v.empty()) return 0;
                for (int i = 0; i < 8; ++i)
                    if (v[0].raw == gramsci::scene::particleAttrNames()[i]) return i;
                return 0;
            };
            pcolor_by = attr(pc);
            psize_by = attr(ps);
        }
        fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);

        const std::string view = p.getString("view", "3d");
        if (view == "top") cam.setPreset(sphere::ViewPreset::Top);
        else if (view == "front") cam.setPreset(sphere::ViewPreset::Front);
        else if (view == "side") cam.setPreset(sphere::ViewPreset::Side);
        else cam.setPreset(sphere::ViewPreset::View3D);

        selected = std::clamp(static_cast<int>(p.getFloat("select", 0.0f)), 0, count() - 1);
        initial_src = src;
        initial_spk = spk;
        initial_layout = spk_layout;
        trails.assign(src.size(), {});

        const float size = p.getFloat("size", 0.0f);
        const float w = p.getFloat("width w", size > 0.0f ? size : 320.0f);
        setSize(w, p.getFloat("height h", size > 0.0f ? size : w + 40.0f));
        st.expandedH = std::max(height(), 140);
        if (!st.expanded) setSize(width(), static_cast<int>(plane::kHeaderH));
        setResizable(true, 120, static_cast<int>(plane::kHeaderH), false);

        st.palette(p.getBool("dark", true) && !p.getBool("light", false));
        st.label = "gr.spat.3d";
        st.flagsFrom(p);
        useTheme(p);
        if (st.colorsFrom(p)) markManualColors();

        output_clock = clock_new(this, reinterpret_cast<t_method>(&GrSpat3d::onOutputClock));
        spk_explicit_ = (p.positionalCount() > 1 || p.has("layout") || p.has("speakers3d") || p.has("speakers") ||
                         p.has("imaginary")) && !spk.empty();
        src_explicit_ = p.positionalCount() > 0 || p.has("sources") || p.has("sources3d") || p.has("srcpos") ||
                        p.has("positions");
        initScene(p.getString("scene", ""));
        createInlets(4);
        createOutlets(3);
        link_sync_.start(&hdr.pd, hdr.canvas, OutInfo, hdr.out[OutInfo], &scene_);
    }

    // ------------------------------------------------------------------ model helpers
    int count() const { return static_cast<int>(src.size()); }

    int activeCount() const {
        int n = 0;
        for (const auto& s : src) if (s.active) ++n;
        return n;
    }

    bool isActive(int i) const { return i >= 0 && i < count() && src[static_cast<size_t>(i)].active; }

    int firstActive(int exclude = -1) const {
        for (int i = 0; i < count(); ++i)
            if (i != exclude && src[static_cast<size_t>(i)].active) return i;
        return -1;
    }

    int nextActiveFrom(int start, int dir) const {
        const int n = count();
        if (n <= 0) return -1;
        for (int step = 1; step <= n; ++step) {
            const int i = (start + dir * step % n + n) % n;
            if (src[static_cast<size_t>(i)].active) return i;
        }
        return -1;
    }

    int realSpkCount() const {
        int n = 0;
        for (const auto& s : spk) if (!s.imaginary) ++n;
        return n;
    }

    // a layout by name, or "none": no loudspeakers at all, only sources (and the particles of a scene) are shown
    bool applyLayoutWord(const std::string& word) {
        if (word == "none") {
            spk.clear();
            spk_layout = "none";
            hull_dirty = true;
            return true;
        }
        return sphere::layoutByName(word, spk, &spk_layout);
    }

    bool parseSpeakers(const std::vector<gramsci::AtomValue>& w, bool allow3D) {
        std::string name;
        std::vector<Spk3D> parsed;
        if (!sphere::parseSpkList(w, parsed, name, allow3D) || parsed.empty()) {
            pd_error(this, "gr.spat.3d: speakers3d takes a layout, ring <n> [offset] [el] or triples <az el r ...>; "
                     "speakers takes pairs <az el ...>");
            return false;
        }
        spk = std::move(parsed);
        spk_layout = name;
        hull_dirty = true;
        fallback_warned = false;
        return true;
    }

    bool parseSources(const std::vector<gramsci::AtomValue>& w) {
        if (w.size() % 4 != 0 || w.empty()) {
            pd_error(this, "gr.spat.3d: sources takes a number, or quadruples of az el r spread");
            return false;
        }
        const int n = std::min(kMaxSources, static_cast<int>(w.size() / 4));
        std::vector<Src3D> next;
        for (int i = 0; i < n; ++i) {
            const size_t k = static_cast<size_t>(i * 4);
            if (w[k].is_symbol || w[k + 1].is_symbol || w[k + 2].is_symbol || w[k + 3].is_symbol) return false;
            next.push_back({sphere::wrap180(w[k].f), std::clamp(w[k + 1].f, -90.0f, 90.0f),
                            std::clamp(w[k + 2].f, 0.0f, sphere::kMaxRadius),
                            std::clamp(w[k + 3].f, 0.0f, 1.0f), "", true});
        }
        src = std::move(next);
        trails.assign(src.size(), {});
        selected = std::clamp(selected, 0, count() - 1);
        return true;
    }

    std::string sourceText() const {
        std::ostringstream ss;
        for (size_t i = 0; i < src.size(); ++i) {
            if (i > 0) ss << ' ';
            ss << sphere::compactText(src[i].az) << ' ' << sphere::compactText(src[i].el) << ' '
               << sphere::compactText(src[i].r) << ' ' << sphere::compactText(src[i].spread);
        }
        return ss.str();
    }

    std::string speakerText() const {
        if (spk_layout != "custom") return spk_layout;
        std::ostringstream ss;
        for (size_t i = 0; i < spk.size(); ++i) {
            if (spk[i].imaginary) continue;
            if (ss.tellp() > 0) ss << ' ';
            ss << sphere::compactText(spk[i].az) << ' ' << sphere::compactText(spk[i].el) << ' '
               << sphere::compactText(spk[i].r);
        }
        return ss.str();
    }

    void updateVbapStatus(bool outputInfo) {
        bool nowFallback = false;
        if (law == Law::Vbap && !spk.empty()) {
            if (hull_dirty) {
                sphere::rebuildHull(spk, hull);
                hull_dirty = false;
            }
            nowFallback = !hull.valid;
        }
        const bool changed = nowFallback != vbap_fallback;
        vbap_fallback = nowFallback;
        if (vbap_fallback && !fallback_warned) {
            fallback_warned = true;
            pd_error(this, "gr.spat.3d: VBAP triangulation failed; falling back to DBAP");
        }
        if (!vbap_fallback) fallback_warned = false;
        if (outputInfo && changed) {
            t_atom a;
            SETFLOAT(&a, vbap_fallback ? 1.0f : 0.0f);
            outletAnything(OutInfo, gensym("fallback"), 1, &a);
        }
    }

    std::vector<float> gainsFor(const Src3D& s) {
        if (spk.empty()) return {};
        if (!s.active) return std::vector<float>(static_cast<size_t>(realSpkCount()), 0.0f);
        if (law == Law::Dbap) return sphere::computeDbap3D(s, spk, rolloff, blur, att);
        if (hull_dirty) {
            sphere::rebuildHull(spk, hull);
            hull_dirty = false;
        }
        bool fellBack = false;
        auto g = sphere::computeVbap3D(s, spk, hull, rolloff, blur, att, &fellBack);
        if (fellBack && !vbap_fallback) {
            vbap_fallback = true;
            if (!fallback_warned) {
                fallback_warned = true;
                pd_error(this, "gr.spat.3d: VBAP triangulation failed; falling back to DBAP");
            }
        }
        return g;
    }

    // ------------------------------------------------------------------ output
    void emitPosition(int i) {
        const Src3D& s = src[static_cast<size_t>(i)];
        t_atom a[4];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        if (xyzOut()) {
            const sphere::Vec3f w = sphere::toWorld(s.az, s.el, s.r);
            SETFLOAT(&a[1], w.x);
            SETFLOAT(&a[2], w.y);
            SETFLOAT(&a[3], w.z);
            outletAnything(OutPos, gensym("xyz"), 4, a);
        } else {
            SETFLOAT(&a[1], s.az);
            SETFLOAT(&a[2], s.el);
            SETFLOAT(&a[3], s.r);
            outletAnything(OutPos, gensym("pos"), 4, a);
        }
    }

    void emitSpread(int i) {
        if (out_mode != OutputMode::Engine || i < 0 || i >= count()) return;
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], src[static_cast<size_t>(i)].spread);
        outletAnything(OutPos, gensym("spread"), 2, a);
    }

    void emitActive(int i) {
        if (out_mode != OutputMode::Engine || i < 0 || i >= count()) return;
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], src[static_cast<size_t>(i)].active ? 1.0f : 0.0f);
        outletAnything(OutPos, gensym("active"), 2, a);
    }

    void emitZeroGains(int i) {
        const int nReal = realSpkCount();
        if (nReal <= 0) return;
        std::vector<t_atom> a(1 + static_cast<size_t>(nReal));
        SETFLOAT(&a[0], static_cast<t_float>(i));
        for (int k = 0; k < nReal; ++k) SETFLOAT(&a[1 + static_cast<size_t>(k)], 0.0f);
        outletList(OutGains, static_cast<int>(a.size()), a.data());
    }

    void emitGains(int i) {
        const auto g = gainsFor(src[static_cast<size_t>(i)]);
        if (g.empty()) return;
        std::vector<t_atom> a(1 + g.size());
        SETFLOAT(&a[0], static_cast<t_float>(i));
        for (size_t k = 0; k < g.size(); ++k) SETFLOAT(&a[1 + k], g[k]);
        outletList(OutGains, static_cast<int>(a.size()), a.data());
    }

    void clearGains(int from) {
        for (int s = count(); s < from; ++s) emitZeroGains(s);
    }

    void pushTrail(int i) {
        if (!show_trail || i < 0 || i >= count()) return;
        const sphere::Vec3f w = sphere::toWorld(src[static_cast<size_t>(i)].az,
                                                src[static_cast<size_t>(i)].el,
                                                src[static_cast<size_t>(i)].r);
        auto& q = trails[static_cast<size_t>(i)];
        if (!q.empty()) {
            const float dx = w.x - q.back().x, dy = w.y - q.back().y, dz = w.z - q.back().z;
            if (dx * dx + dy * dy + dz * dz < 1e-4f) return;
        }
        q.push_back({w.x, w.y, w.z});
        while (q.size() > static_cast<size_t>(trail_len)) q.pop_front();
    }

    void modify(int i, const Src3D& next, bool output) {
        const bool spreadChanged = next.spread != src[static_cast<size_t>(i)].spread;
        const bool activeChanged = next.active != src[static_cast<size_t>(i)].active;
        src[static_cast<size_t>(i)] = next;
        if (next.active) pushTrail(i);
        redraw();
        if (!output) return;
        scene_.publishSourceOne(i, next.az, next.el, next.r, next.spread, next.active);
        if (activeChanged && out_mode == OutputMode::Engine) emitActive(i);
        if (next.active) {
            emitPosition(i);
            if (spreadChanged && out_mode == OutputMode::Engine) emitSpread(i);
            emitGains(i);
        } else {
            emitZeroGains(i);
        }
    }

    void selectSource(int i, bool output) {
        if (i < 0 || i >= count()) i = std::clamp(i, 0, count() - 1);
        if (!isActive(i)) {
            const int fa = firstActive();
            if (fa >= 0) i = fa;
        }
        selected = std::clamp(i, 0, count() - 1);
        redraw();
        if (output) {
            t_atom a;
            SETFLOAT(&a, static_cast<t_float>(selected));
            outletAnything(OutInfo, gensym("select"), 1, &a);
        }
    }

    void emitCount() {
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(activeCount()));
        SETFLOAT(&a[1], static_cast<t_float>(realSpkCount()));
        outletAnything(OutInfo, gensym("count"), 2, a);
    }

    void emitCamera() {
        t_atom a[2];
        SETFLOAT(&a[0], cam.yaw);
        SETFLOAT(&a[1], cam.pitch);
        outletAnything(OutInfo, gensym("cam"), 2, a);
    }

    void emitAllGains() {
        updateVbapStatus(true);
        for (int i = 0; i < count(); ++i) emitGains(i);
    }

    // a new speaker setup
    void speakersChanged(bool output) {
        fallback_warned = false;
        redraw();
        updateVbapStatus(output);
        if (!output) return;
        if (!spk.empty()) scene_.publishSpeakers(spk);       // "none" leaves the speakers to the scene
        emitCount();
        emitAllGains();
    }

    // new sources are placed on a ring; those that stay keep their place
    void setCount(int n, bool output) {
        n = std::clamp(n, 1, kMaxSources);
        const int old = count();
        for (auto& s : src) s.active = true;
        if (n == old) return;
        if (n < old) {
            src.resize(static_cast<size_t>(n));
        } else {
            const auto fill = sphere::sourceRing(n, 0.0f, 1.0f);
            for (int i = old; i < n; ++i) src.push_back(fill[static_cast<size_t>(i)]);
        }
        listChanged(old, output);
    }

    void listChanged(int oldCount, bool output) {
        if (!isActive(selected)) {
            const int fa = firstActive();
            selected = fa >= 0 ? fa : 0;
        } else {
            selected = std::clamp(selected, 0, count() - 1);
        }
        trails.assign(src.size(), {});
        hover_idx = -1;
        redraw();
        if (!output) return;
        scene_.publishSources(src);
        clearGains(oldCount);
        emitCount();
        selectSource(selected, true);
        for (int i = 0; i < count(); ++i) {
            if (out_mode == OutputMode::Engine) emitActive(i);
            if (src[static_cast<size_t>(i)].active) {
                emitPosition(i);
                if (out_mode == OutputMode::Engine) emitSpread(i);
                emitGains(i);
            } else {
                emitZeroGains(i);
            }
        }
    }

    void addSource(Src3D s, bool output) {
        s.az = sphere::wrap180(s.az);
        s.el = std::clamp(s.el, -90.0f, 90.0f);
        s.r = std::clamp(s.r, 0.0f, sphere::kMaxRadius);
        s.spread = std::clamp(s.spread, 0.0f, 1.0f);
        s.active = true;
        int reuse = -1;
        for (int i = 0; i < count(); ++i)
            if (!src[static_cast<size_t>(i)].active) { reuse = i; break; }
        if (reuse >= 0) {
            src[static_cast<size_t>(reuse)] = std::move(s);
            if (static_cast<size_t>(reuse) < trails.size()) trails[static_cast<size_t>(reuse)].clear();
            selected = reuse;
        } else {
            if (count() >= kMaxSources) {
                pd_error(this, "gr.spat.3d: at most %d sources", kMaxSources);
                return;
            }
            src.push_back(std::move(s));
            trails.emplace_back();
            selected = count() - 1;
        }
        pushTrail(selected);
        redraw();
        if (output) {
            scene_.publishSources(src);
            emitCount();
            selectSource(selected, true);
            if (out_mode == OutputMode::Engine) emitActive(selected);
            emitPosition(selected);
            if (out_mode == OutputMode::Engine) emitSpread(selected);
            emitGains(selected);
        }
    }

    void removeSource(int i, bool output) {
        if (activeCount() <= 1 || i < 0 || i >= count() || !src[static_cast<size_t>(i)].active) return;
        src[static_cast<size_t>(i)].active = false;
        if (static_cast<size_t>(i) < trails.size()) trails[static_cast<size_t>(i)].clear();
        if (hover_idx == i) hover_idx = -1;
        const int prevSelected = selected;
        if (selected == i) {
            const int nxt = nextActiveFrom(i, 1);
            if (nxt >= 0) selected = nxt;
        }
        redraw();
        if (!output) return;
        scene_.publishSourceActive(i, false);
        emitCount();
        if (selected != prevSelected) {
            t_atom a;
            SETFLOAT(&a, static_cast<t_float>(selected));
            outletAnything(OutInfo, gensym("select"), 1, &a);
        }
        if (out_mode == OutputMode::Engine) emitActive(i);
        emitZeroGains(i);
    }

    static void onOutputClock(GrSpat3d* x) {
        gramsci::StateLock lk(x->stateMutex());
        if (x->scene_pending_) {
            x->scene_pending_ = false;
            x->scene_particles_.clear();
            x->scene_.setScene(x->pending_scene_, x->hdr.canvas, false);
        }
        const int upto = x->pending_clear;
        x->pending_clear = 0;
        if (upto > 0) x->listChanged(upto, true);
    }

    // ------------------------------------------------------------------ geometry
    plane::Layout lay() const {
        return plane::layout(static_cast<float>(width()), static_cast<float>(height()), st,
                             -extent, -extent, 2.0f * extent, zoom_slider);
    }

    std::vector<plane::Slot> barSlots() const {
        const bool xyz = xyzOut();
        const float fw = textWidth(xyz ? "x -0.00" : "az -180", 8.0f) + 6.0f;
        const std::vector<plane::SlotSpec> left = {
            {BandPrev, 11.0f, 0.0f}, {Readout, textWidth("00/00", 8.0f) + 4.0f, 0.0f}, {BandNext, 11.0f, 0.0f},
            {FieldA, fw, 4.0f},
            {FieldB, textWidth(xyz ? "y -0.00" : "el -90", 8.0f) + 6.0f, 2.0f},
            {FieldR, textWidth(xyz ? "z -0.00" : "r 0.00", 8.0f) + 6.0f, 2.0f},
            {LawName, textWidth(law == Law::Vbap && vbap_fallback ? "vbap!" : "dbap", 8.0f) + 8.0f, 4.0f}};
        const std::vector<plane::SlotSpec> right = {{Add, 14.0f, 6.0f}, {Remove, 14.0f, 0.0f}};
        return plane::barLayout(static_cast<float>(width()), left, right);
    }

    void hitSource(const plane::Layout& L, float x, float y, int& outIdx, bool& outEdge) const {
        outIdx = -1;
        outEdge = false;
        const sphere::SphereGeom sg = sphere::makeGeom(L, extent);
        float bestZ = -1e9f;
        for (int i = 0; i < count(); ++i) {
            const auto& s = src[static_cast<size_t>(i)];
            if (!s.active || !show_src) continue;
            const sphere::Vec3f w = sphere::toWorld(s.az, s.el, s.r);
            const sphere::Proj p = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            const float d = std::hypot(x - p.sx, y - p.sy);
            const float bias = (i == selected) ? 0.5f : 0.0f;
            if (d <= 10.0f && p.camZ + bias > bestZ) {
                outIdx = i;
                outEdge = false;
                bestZ = p.camZ + bias;
            }
        }
        if (outIdx >= 0) return;
        for (int i = 0; i < count(); ++i) {
            const auto& s = src[static_cast<size_t>(i)];
            if (!s.active || s.spread <= 0.01f) continue;
            const sphere::Vec3f w = sphere::toWorld(s.az, s.el, s.r);
            const sphere::Proj p = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            const float sr = std::max(plane::kHandle + 3.0f, s.spread * sg.unitR * 0.55f * p.persp);
            if (std::abs(std::hypot(x - p.sx, y - p.sy) - sr) <= 4.5f) {
                outIdx = i;
                outEdge = true;
                return;
            }
        }
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        const plane::Layout L = lay();
        const bool shift = (mods & 1) != 0;
        alt_drag = plane::altDown(mods, isPlugDataBackend());
        constrain = shift;
        const bool dbl = clicks.press(x, y);
        press_x = x;
        press_y = y;
        drag = Drag::None;

        if (L.headerH > 0.0f && y <= L.headerH) {
            const float W = static_cast<float>(width());
            if (!st.expanded || plane::inCollapseBtn(W, x)) {
                plane::setExpanded(*this, st, !st.expanded);
                return;
            }
            for (const auto& c : sphere::headerViewChips(*this, W)) {
                if (x >= c.x && x <= c.x + c.w) {
                    cam.setPreset(c.preset);
                    redraw();
                    emitCamera();
                    return;
                }
            }
            return;
        }
        if (L.barH > 0.0f && y >= L.barY) {
            pressBar(x, dbl);
            return;
        }
        if (plane::ZoomSlider::inside(L, x, y)) {
            setExtent(zoom.pressed(L, y, extent, kMinExtent, kMaxExtent, initial_extent, dbl));
            if (zoom.dragging) drag = Drag::Zoom;
            redraw();
            return;
        }

        int hi = -1;
        bool edge = false;
        hitSource(L, x, y, hi, edge);
        if (hi >= 0) {
            selectSource(hi, true);
            if (edge) {
                drag = Drag::Spread;
                drag_index = hi;
                drag_start = src[static_cast<size_t>(hi)];
                return;
            }
            if (dbl) {
                Src3D next = src[static_cast<size_t>(hi)];
                next.spread = 0.0f;
                modify(hi, next, true);
                return;
            }
            drag = Drag::Source;
            drag_index = hi;
            drag_start = src[static_cast<size_t>(hi)];
            return;
        }

        if (dbl) {
            const sphere::SphereGeom sg = sphere::makeGeom(L, extent);
            float az = 0.0f, el = 0.0f, r = 1.0f;
            sphere::Vec3f right, up, eye;
            cam.basis(right, up, eye);
            const float du = (x - sg.cx) / std::max(10.0f, sg.unitR / sg.extent);
            const float dv = -(y - sg.cy) / std::max(10.0f, sg.unitR / sg.extent);
            if (cam.preset == sphere::ViewPreset::Top) {
                sphere::worldToSpherical(du, dv, 0.0f, az, el, r);
                r = std::clamp(r, 0.0f, extent);
            } else {
                const float z2 = std::max(0.0f, 1.0f - du * du - dv * dv);
                const float depthOff = std::sqrt(z2);
                const sphere::Vec3f p{right.x * du + up.x * dv + eye.x * depthOff,
                                      right.y * du + up.y * dv + eye.y * depthOff,
                                      right.z * du + up.z * dv + eye.z * depthOff};
                sphere::worldToSpherical(p.x, p.y, p.z, az, el, r);
                r = 1.0f;
            }
            addSource({az, el, r, 0.0f, ""}, true);
            return;
        }

        drag = Drag::Orbit;
        cam_yaw0 = cam.yaw;
        cam_pitch0 = cam.pitch;
    }

    void pressBar(float x, bool dbl) {
        const int item = plane::slotAt(barSlots(), x);
        drag_index = selected;
        drag_start = src[static_cast<size_t>(selected)];
        switch (item) {
            case BandPrev: {
                const int p = nextActiveFrom(selected, -1);
                if (p >= 0) selectSource(p, true);
                break;
            }
            case BandNext: {
                const int n = nextActiveFrom(selected, 1);
                if (n >= 0) selectSource(n, true);
                break;
            }
            case FieldA: drag = Drag::FieldA; break;
            case FieldB: drag = Drag::FieldB; break;
            case FieldR:
                if (dbl && !xyzOut()) {
                    Src3D p = drag_start;
                    p.r = 1.0f;
                    modify(selected, p, true);
                } else {
                    drag = Drag::FieldR;
                }
                break;
            case LawName:
                law = law == Law::Dbap ? Law::Vbap : Law::Dbap;
                fallback_warned = false;
                redraw();
                emitAllGains();
                break;
            case Add: {
                Src3D p = drag_start;
                p.az = sphere::wrap180(-p.az);
                if (std::abs(p.az) < 5.0f) p.az = 45.0f;
                p.name.clear();
                addSource(p, true);
                break;
            }
            case Remove: removeSource(selected, true); break;
            default: break;
        }
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (drag == Drag::None) return;
        if (drag == Drag::Orbit) {
            cam.orbitDelta(x - press_x, y - press_y, cam_yaw0, cam_pitch0);
            redraw();
            return;
        }
        if (drag == Drag::Zoom) {
            setExtent(zoom.draggedTo(lay(), y, kMinExtent, kMaxExtent, constrain));
            return;
        }
        if (drag_index < 0 || drag_index >= count()) return;
        const plane::Layout L = lay();
        const sphere::SphereGeom sg = sphere::makeGeom(L, extent);
        Src3D next = src[static_cast<size_t>(drag_index)];
        const float dy = y - press_y;

        if (drag == Drag::FieldA || drag == Drag::FieldB || drag == Drag::FieldR) {
            if (xyzOut()) {
                sphere::Vec3f w = sphere::toWorld(drag_start.az, drag_start.el, drag_start.r);
                const float d = -dy * 0.01f;
                float& axis = drag == Drag::FieldA ? w.x : (drag == Drag::FieldB ? w.y : w.z);
                const float lim = std::max(extent, std::abs(axis));
                axis = std::clamp(axis + d, -lim, lim);
                sphere::worldToSpherical(w.x, w.y, w.z, next.az, next.el, next.r);
            } else {
                if (drag == Drag::FieldA) next.az = sphere::wrap180(drag_start.az - dy * 1.0f);
                else if (drag == Drag::FieldB) next.el = std::clamp(drag_start.el - dy * 0.6f, -90.0f, 90.0f);
                else next.r = std::clamp(drag_start.r - dy * 0.01f, 0.0f, std::max(extent, drag_start.r));
            }
            modify(drag_index, next, true);
            return;
        }

        if (drag == Drag::Spread) {
            const sphere::Vec3f w = sphere::toWorld(drag_start.az, drag_start.el, drag_start.r);
            const sphere::Proj pr = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            const float pxDist = std::hypot(x - pr.sx, y - pr.sy);
            next.spread = std::clamp(pxDist / std::max(20.0f, sg.unitR * 0.55f * pr.persp), 0.0f, 1.0f);
            modify(drag_index, next, true);
            return;
        }

        cam.dragPoint(drag_start.az, drag_start.el, drag_start.r,
                      x - press_x, y - press_y, sg.unitR, sg.extent,
                      constrain, alt_drag, true, 0.0f, extent,
                      next.az, next.el, next.r);
        modify(drag_index, next, true);
    }

    void mouseReleased(float, float, int) {
        if (drag == Drag::Orbit) emitCamera();
        drag = Drag::None;
        if (zoom.dragging) {
            zoom.dragging = false;
            redraw();
        }
    }

    void setExtent(float e) {
        e = std::clamp(e, kMinExtent, kMaxExtent);
        if (e == extent) return;
        extent = e;
        redraw();
    }

    void mouseMoved(float x, float y, int) {
        const plane::Layout L = lay();
        int hi = -1;
        bool edge = false;
        const bool on_zoom = plane::ZoomSlider::inside(L, x, y);
        if (on_zoom != zoom.hover) {
            zoom.hover = on_zoom;
            redraw();
        }
        if (!((L.headerH > 0.0f && y <= L.headerH) || (L.barH > 0.0f && y >= L.barY) || on_zoom))
            hitSource(L, x, y, hi, edge);
        if (hi != hover_idx || edge != hover_edge) {
            hover_idx = hi;
            hover_edge = edge;
            redraw();
        }
    }

    // ------------------------------------------------------------------ draw
    void onResized(int, int h) {
        if (st.expanded && h >= 80) st.expandedH = h;
        repaint(gramsci::LAYER_ALL);
    }

    void draw(Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const plane::Layout L = lay();
        const sphere::SphereGeom sg = sphere::makeGeom(L, extent);

        plane::drawFrame(g, W, H, st, !isPlugDataBackend());
        if (!st.expanded) {
            if (L.headerH > 0.0f) {
                float c0 = 0.0f, c1 = 0.0f;
                const std::string title = (law == Law::Vbap && vbap_fallback) ? (st.label + " [dbap fallback]") : st.label;
                sphere::drawHeaderWithViews(*this, g, L, st, W, title, "", cam.preset, c0, c1);
            }
            return;
        }

        sphere::drawSphereGrid(g, cam, sg, st, false);
        if (show_rings) drawDistanceRings(g, sg);
        if (show_trail) {
            for (int i = 0; i < count(); ++i)
                if (src[static_cast<size_t>(i)].active)
                    sphere::drawTrail3D(g, cam, sg, trails[static_cast<size_t>(i)], st.of(i));
        }

        std::vector<float> spkLevels(static_cast<size_t>(realSpkCount()), 0.0f);
        if (show_spk && show_levels && isActive(selected)) {
            const auto gsel = gainsFor(src[static_cast<size_t>(selected)]);
            for (size_t k = 0; k < spkLevels.size() && k < gsel.size(); ++k) spkLevels[k] = gsel[k];
        }

        struct DrawItem {
            int kind;   // 0 = head, 1 = ref speaker, 2 = source, 3 = scene particle
            int idx;
            int realIdx;
            float camZ;
            float pAlpha;
            float pCol = 0.5f, pSize = 0.5f;
            sphere::Vec3f w;
            sphere::Proj pr;
        };
        std::vector<DrawItem> items;
        size_t partCount = 0;
        if (show_particles)
            for (const auto& kv : scene_particles_) partCount += kv.second.size();
        items.reserve(spk.size() + src.size() + partCount + 1);
        const sphere::Proj centerPr = cam.project(0.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        if (show_head) items.push_back({0, -1, -1, centerPr.camZ, 1.0f, 0.5f, 0.5f, {}, centerPr});
        int rIdx = 0, iIdx = realSpkCount();
        for (int i = 0; show_spk && i < static_cast<int>(spk.size()); ++i) {
            const auto& sp = spk[static_cast<size_t>(i)];
            const sphere::Vec3f w = sphere::toWorld(sp.az, sp.el, sp.r);
            const sphere::Proj pr = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            items.push_back({1, i, sp.imaginary ? iIdx++ : rIdx++, pr.camZ, 1.0f, 0.5f, 0.5f, w, pr});
        }
        if (show_particles) {
            for (const auto& kv : scene_particles_) {
                for (const auto& pt : kv.second) {
                    const sphere::Vec3f w = sphere::toWorld(pt.az, pt.el, pt.r);
                    const sphere::Proj pr = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
                    DrawItem di{3, pt.src, -1, pr.camZ + 5e-5f, pt.alpha, 0.5f, 0.5f, w, pr};
                    di.pCol = gramsci::scene::particleNorm(pt, static_cast<gramsci::scene::PAttr>(pcolor_by));
                    di.pSize = gramsci::scene::particleNorm(pt, static_cast<gramsci::scene::PAttr>(psize_by));
                    items.push_back(di);
                }
            }
        }
        for (int i = 0; i < count(); ++i) {
            const auto& s = src[static_cast<size_t>(i)];
            if (!s.active || !show_src) continue;
            const sphere::Vec3f w = sphere::toWorld(s.az, s.el, s.r);
            const sphere::Proj pr = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            items.push_back({2, i, -1, pr.camZ + 1e-4f, 1.0f, 0.5f, 0.5f, w, pr});
        }
        std::sort(items.begin(), items.end(), [](const DrawItem& a, const DrawItem& b) {
            return a.camZ < b.camZ;
        });

        for (const auto& it : items) {
            if (it.kind == 0) {
                sphere::drawListenerHead(g, cam, sg, st);
            } else if (it.kind == 1) {
                const auto& sp = spk[static_cast<size_t>(it.idx)];
                const float lvl = (!sp.imaginary && it.realIdx < static_cast<int>(spkLevels.size()))
                                    ? spkLevels[static_cast<size_t>(it.realIdx)]
                                    : 0.0f;
                sphere::drawSpeakerMarker(*this, g, st, it.pr, centerPr, sp, it.realIdx, false, false, lvl,
                                          show_labels && sphere::roomForLabels(sg) &&
                                              !sphere::labelHidden(cam, sg, spk, static_cast<size_t>(it.idx)),
                                          sphere::markerScale(sg));
            } else if (it.kind == 3) {
                const float alpha = it.pAlpha * (0.30f + 0.60f * it.pr.depth);
                const float grow = psize_by ? 0.5f + 1.5f * it.pSize : 1.0f;     // 0.5x .. 2x with the attribute
                const float rad = (1.8f + 1.4f * it.pAlpha) * it.pr.persp * grow * pscale;
                if (pcolor_by) {
                    float cr, cg, cb;
                    gramsci::scene::particleRamp(it.pCol, cr, cg, cb);
                    g.setColor(Color::fromRGBFloat(cr, cg, cb, alpha));
                } else {
                    const Color pcol = (it.idx >= 0) ? st.of(it.idx) : st.hl;
                    g.setColor(pcol.withAlpha(alpha));
                }
                g.fillEllipse(it.pr.sx - rad, it.pr.sy - rad, 2.0f * rad, 2.0f * rad);
            } else {
                const auto& s = src[static_cast<size_t>(it.idx)];
                const Color col = st.of(it.idx);
                const float alpha = 0.45f + 0.55f * it.pr.depth;
                if (show_droplines || show_spokes)
                    sphere::drawDropLine(g, cam, sg, it.w, col, show_spokes, show_droplines, alpha);
                sphere::drawSourceMarker(*this, g, st, sg, it.pr, s, it.idx, col,
                                         it.idx == selected, it.idx == hover_idx);
            }
        }

        sphere::drawSphereGrid(g, cam, sg, st, true);
        sphere::drawCardinalLabels(*this, g, cam, sg, st);
        zoom.draw(*this, g, L, st, extent, kMinExtent, kMaxExtent);

        if (L.headerH > 0.0f) {
            float c0 = 0.0f, c1 = 0.0f;
            const std::string title = (law == Law::Vbap && vbap_fallback) ? (st.label + " [dbap fallback]") : st.label;
            sphere::drawHeaderWithViews(*this, g, L, st, W, title, "", cam.preset, c0, c1);
        }
        if (L.barH > 0.0f) drawControlBar(g, L, W);
    }

    // circles of radius 2, 3... on the equatorial plane, numbered: how far outside the sphere the sources are
    void drawDistanceRings(Graphics& g, const sphere::SphereGeom& sg) {
        constexpr size_t N = 72;
        for (int k : plane::distanceRings(extent)) {
            const float r = static_cast<float>(k);
            std::array<sphere::Vec3f, N> ring;
            for (size_t i = 0; i < N; ++i) {
                const float a = static_cast<float>(i) * (2.0f * sphere::kPi / static_cast<float>(N));
                ring[i] = {-r * std::sin(a), r * std::cos(a), 0.0f};
            }
            sphere::strokeCurveHalf(g, cam, sg, ring, false, st.grid.withAlpha(0.5f), 0.9f);
            sphere::strokeCurveHalf(g, cam, sg, ring, true, st.grid.withAlpha(0.75f), 0.9f);
            if (std::abs(cam.pitch) < 8.0f) continue;              // seen edge on: the numbers would pile up
            const float d = r * 0.70710678f;                       // front right
            const sphere::Proj p = cam.project(d, d, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
            const std::string n = std::to_string(k);
            g.setColor(st.text.withAlpha(0.65f));
            drawTextCY(g, n, p.sx + 2.0f, p.sy - 5.0f, textWidth(n, 7.0f) + 4.0f, 7.0f);
        }
    }

    void drawControlBar(Graphics& g, const plane::Layout& L, float W) {
        plane::drawBar(g, L, st, W);
        const auto slots = barSlots();
        const Src3D& s = src[static_cast<size_t>(selected)];
        const sphere::Vec3f w = sphere::toWorld(s.az, s.el, s.r);
        const bool xyz = xyzOut();
        for (const auto& slot : slots) {
            switch (slot.id) {
                case BandPrev: plane::barIcon(g, L, slot, "chevron-left", 10.0f, st.barInk); break;
                case Readout:
                    plane::barText(*this, g, L, slot, std::to_string(selected) + "/" + std::to_string(activeCount()), st.barInk);
                    break;
                case BandNext: plane::barIcon(g, L, slot, "chevron-right", 10.0f, st.barInk); break;
                case FieldA:
                    plane::barText(*this, g, L, slot,
                                   xyz ? ("x " + plane::number(w.x)) : ("az " + sphere::angleText(s.az)),
                                   drag == Drag::FieldA ? st.hl : st.barInk);
                    break;
                case FieldB:
                    plane::barText(*this, g, L, slot,
                                   xyz ? ("y " + plane::number(w.y)) : ("el " + sphere::angleText(s.el)),
                                   drag == Drag::FieldB ? st.hl : st.barInk);
                    break;
                case FieldR:
                    plane::barText(*this, g, L, slot,
                                   xyz ? ("z " + plane::number(w.z)) : ("r " + plane::number(s.r)),
                                   drag == Drag::FieldR ? st.hl : st.barInk);
                    break;
                case LawName:
                    plane::barText(*this, g, L, slot,
                                   (law == Law::Vbap && vbap_fallback) ? "vbap!" : kLawNames[static_cast<int>(law)],
                                   (law == Law::Vbap && vbap_fallback) ? st.hl : st.point);
                    break;
                case Add: plane::barIcon(g, L, slot, "plus", 10.0f, st.barInk); break;
                case Remove:
                    plane::barIcon(g, L, slot, "minus", 10.0f, activeCount() > 1 ? st.barInk : st.barInk.withAlpha(0.28f));
                    break;
                default: break;
            }
        }
    }

    // ------------------------------------------------------------------ Pd messages
    void onBang(int) {
        emitCount();
        selectSource(selected, true);
        updateVbapStatus(false);
        for (int i = 0; i < count(); ++i) {
            if (out_mode == OutputMode::Engine) emitActive(i);
            if (src[static_cast<size_t>(i)].active) {
                emitPosition(i);
                if (out_mode == OutputMode::Engine) emitSpread(i);
                emitGains(i);
            } else {
                emitZeroGains(i);
            }
        }
    }

    void onFloat(int, float f) { selectSource(static_cast<int>(f), true); }

    // <source> <a> <b> [c] [spread], in the output coordinates
    void onList(int, int argc, t_atom* argv) { handlePos(xyzOut(), argc, argv, true); }

    // inlets 1..3: azimuth, elevation and distance (or x, y, z) of the selected source;
    // rightmost inlet (3) also accepts `scene <name>` for cable-based scene linking
    void onInlet(int inlet, t_symbol* s, int argc, t_atom* argv) {
        if (inlet == 3 && s && std::strcmp(s->s_name, "scene") == 0 && argc >= 1) {
            handle("scene", argc, argv, false);
            return;
        }
        if (inlet < 1 || inlet > 3 || argc < 1 || argv[0].a_type != A_FLOAT) return;
        const float v = atom_getfloat(&argv[0]);
        Src3D next = src[static_cast<size_t>(selected)];
        if (xyzOut()) {
            sphere::Vec3f w = sphere::toWorld(next.az, next.el, next.r);
            (inlet == 1 ? w.x : (inlet == 2 ? w.y : w.z)) = v;
            sphere::worldToSpherical(w.x, w.y, w.z, next.az, next.el, next.r);
            next.r = std::clamp(next.r, 0.0f, sphere::kMaxRadius);
        } else {
            if (inlet == 1) next.az = sphere::wrap180(v);
            else if (inlet == 2) next.el = std::clamp(v, -90.0f, 90.0f);
            else next.r = std::clamp(v, 0.0f, sphere::kMaxRadius);
        }
        modify(selected, next, true);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        handle(s->s_name, argc, argv, true);
    }

    void handlePos(bool xyz, int argc, t_atom* argv, bool output) {
        if (argc < 3 || argv[0].a_type != A_FLOAT) return;
        const int i = static_cast<int>(atom_getfloat(&argv[0]));
        if (i < 0 || i >= count()) {
            pd_error(this, "gr.spat.3d: there is no source %d", i);
            return;
        }
        Src3D next = src[static_cast<size_t>(i)];
        const float a1 = atom_getfloat(&argv[1]);
        const float a2 = atom_getfloat(&argv[2]);
        if (xyz) {
            float x = 0.0f, y = 0.0f, z = 0.0f;
            sphere::sphericalToWorld(next.az, next.el, next.r, x, y, z);
            if (argc >= 4 && argv[3].a_type == A_FLOAT) z = atom_getfloat(&argv[3]);
            sphere::worldToSpherical(a1, a2, z, next.az, next.el, next.r);
            next.r = std::clamp(next.r, 0.0f, sphere::kMaxRadius);
        } else {
            next.az = sphere::wrap180(a1);
            next.el = std::clamp(a2, -90.0f, 90.0f);
            if (argc >= 4 && argv[3].a_type == A_FLOAT) next.r = std::clamp(atom_getfloat(&argv[3]), 0.0f, sphere::kMaxRadius);
        }
        if (argc >= 5 && argv[4].a_type == A_FLOAT) next.spread = std::clamp(atom_getfloat(&argv[4]), 0.0f, 1.0f);
        modify(i, next, output);
    }

    void handleSingleCoord(int which, int argc, t_atom* argv, bool output) {
        if (argc < 1 || argv[0].a_type != A_FLOAT) return;
        int i = selected;
        float val = atom_getfloat(&argv[0]);
        if (argc >= 2 && argv[1].a_type == A_FLOAT) {
            i = static_cast<int>(val);
            val = atom_getfloat(&argv[1]);
        }
        if (i < 0 || i >= count()) {
            pd_error(this, "gr.spat.3d: there is no source %d", i);
            return;
        }
        Src3D next = src[static_cast<size_t>(i)];
        if (which == 0) next.az = sphere::wrap180(val);
        else if (which == 1) next.el = std::clamp(val, -90.0f, 90.0f);
        else next.r = std::clamp(val, 0.0f, sphere::kMaxRadius);
        modify(i, next, output);
    }

    void handle(const std::string& sel, int argc, t_atom* argv, bool output) {
        const auto words = sphere::toAtomValues(argc, argv);
        auto num = [&](int i, float def = 0.0f) {
            return i >= 0 && i < argc && argv[i].a_type == A_FLOAT ? atom_getfloat(&argv[i]) : def;
        };
        auto flag = [&](bool now) { return argc == 0 ? !now : num(0) != 0.0f; };
        auto wordIs = [&](const char* w) { return argc >= 1 && words[0].raw == w; };

        auto rejectSpkIfEditor = [&]() -> bool {
            if (scene_.joined() && scene_.hasEditor() && !restoringState()) {
                if (!spk_rejected_warned) {
                    spk_rejected_warned = true;
                    pd_error(this, "gr.spat.3d: speakers in scene '%s' are managed by gr.spat.speakers",
                             scene_.scene_name.c_str());
                }
                return true;
            }
            return false;
        };

        if (sel == "set") {
            if (restoringState()) restored_keep_ = true;
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && words[0].raw != "set")
                handle(words[0].raw, argc - 1, argv + 1, false);
            else if (argc >= 3)
                handlePos(xyzOut(), argc, argv, false);
        } else if (sel == "scene") {
            scene_particles_.clear();
            scene_.setScene(argc >= 1 ? gramsci::atomsToText(argc, argv) : "none", hdr.canvas, false);
            redraw();
        } else if ((sel == "pos" || sel == "source") && argc >= 3) {
            handlePos(false, argc, argv, output);
        } else if (sel == "xyz" && argc >= 3) {
            handlePos(true, argc, argv, output);
        } else if (sel == "active" && argc >= 2) {
            const bool on = num(1, 1.0f) != 0.0f;
            if (wordIs("all")) {
                for (int i = 0; i < count(); ++i) {
                    Src3D next = src[static_cast<size_t>(i)];
                    next.active = on;
                    modify(i, next, output);
                }
                if (output) emitCount();
            } else {
                const int i = static_cast<int>(num(0, -1.0f));
                if (i < 0 || i >= count()) {
                    pd_error(this, "gr.spat.3d: there is no source %d", i);
                    return;
                }
                if (src[static_cast<size_t>(i)].active != on) {
                    Src3D next = src[static_cast<size_t>(i)];
                    next.active = on;
                    modify(i, next, output);
                    if (!on && selected == i) {
                        const int nxt = firstActive();
                        if (nxt >= 0) selectSource(nxt, output);
                    } else if (on && !isActive(selected)) {
                        selectSource(i, output);
                    }
                    if (output) emitCount();
                }
            }
        } else if (sel == "route") {
            spk_route.clear();
            if (!wordIs("auto")) {
                for (int i = 0; i < argc; ++i)
                    if (argv[i].a_type == A_FLOAT) spk_route.push_back(std::max(0, static_cast<int>(num(i))));
            }
        } else if (sel == "azi" || sel == "az" || sel == "azimuth") {
            handleSingleCoord(0, argc, argv, output);
        } else if (sel == "elev" || sel == "el" || sel == "elevation") {
            handleSingleCoord(1, argc, argv, output);
        } else if (sel == "rho" || sel == "radius" || sel == "distance") {
            handleSingleCoord(2, argc, argv, output);
        } else if (sel == "spread" && argc >= 2) {
            const int i = static_cast<int>(num(0, -1.0f));
            if (i < 0 || i >= count()) return;
            Src3D next = src[static_cast<size_t>(i)];
            next.spread = std::clamp(num(1), 0.0f, 1.0f);
            modify(i, next, output);
        } else if (sel == "name" && argc >= 1) {
            const int i = static_cast<int>(num(0, -1.0f));
            if (i < 0 || i >= count()) return;
            src[static_cast<size_t>(i)].name = gramsci::atomsToText(argc - 1, argv + 1);
            redraw();
        } else if (sel == "add") {
            Src3D s;
            s.az = argc >= 1 ? num(0) : 0.0f;
            s.el = argc >= 2 ? num(1) : 0.0f;
            s.r = argc >= 3 ? num(2, 1.0f) : 1.0f;
            s.spread = argc >= 4 ? num(3) : 0.0f;
            addSource(s, output);
        } else if (sel == "remove") {
            removeSource(argc >= 1 ? static_cast<int>(num(0)) : selected, output);
        } else if ((sel == "sources" || sel == "sources3d") && argc >= 1) {
            const int old = count();
            if (argc == 1) setCount(static_cast<int>(num(0, 1.0f)), output);
            else if (parseSources(words)) listChanged(old, output);
        } else if (sel == "select" && argc >= 1) {
            selectSource(static_cast<int>(num(0)), output);
        } else if (sel == "reset") {
            const int old = count();
            src = initial_src;
            if (!(scene_.joined() && scene_.hasEditor())) {
                spk = initial_spk;
                spk_layout = initial_layout;
                hull_dirty = true;
            }
            listChanged(old, output);
        } else if (sel == "speakers3d") {
            if (rejectSpkIfEditor()) return;
            if (parseSpeakers(words, true)) speakersChanged(output);
        } else if (sel == "speakers") {
            if (rejectSpkIfEditor()) return;
            if (parseSpeakers(words, false)) speakersChanged(output);
        } else if (sel == "layout" && argc >= 1) {
            if (rejectSpkIfEditor()) return;
            const std::string word = sphere::layoutWord(words[0]);
            if (applyLayoutWord(word)) {
                hull_dirty = true;
                speakersChanged(output);
            } else {
                pd_error(this, "gr.spat.3d: unknown layout '%s'", word.c_str());
            }
        } else if (sel == "ring" && argc >= 1) {
            if (rejectSpkIfEditor()) return;
            const int n = std::clamp(static_cast<int>(num(0, 4.0f)), 1, 64);
            const float off = argc >= 2 ? num(1) : 0.0f;
            const float el = argc >= 3 ? std::clamp(num(2), -90.0f, 90.0f) : 0.0f;
            spk = sphere::speakerRing(n, off, el);
            spk_layout = "custom";
            hull_dirty = true;
            speakersChanged(output);
        } else if (sel == "speaker" && argc >= 2) {
            if (rejectSpkIfEditor()) return;
            // <index> <az> [el] [r]: index of a real speaker; the number of speakers appends one
            const int i = static_cast<int>(num(0, -1.0f));
            int at = -1, real = 0;
            for (int k = 0; k < static_cast<int>(spk.size()); ++k)
                if (!spk[static_cast<size_t>(k)].imaginary && real++ == i) at = k;
            if (at < 0 && i == realSpkCount() && static_cast<int>(spk.size()) < gramsci::amb::kMaxSpeakers) {
                at = i;
                spk.insert(spk.begin() + at, Spk3D{});
            }
            if (at < 0) {
                pd_error(this, "gr.spat.3d: there is no speaker %d", i);
                return;
            }
            auto& sp = spk[static_cast<size_t>(at)];
            sp.az = sphere::wrap180(num(1));
            if (argc >= 3) sp.el = std::clamp(num(2), -90.0f, 90.0f);
            if (argc >= 4) sp.r = std::clamp(num(3), 0.05f, sphere::kMaxRadius);
            spk_layout = "custom";
            hull_dirty = true;
            speakersChanged(output);
        } else if (sel == "imaginary") {
            if (rejectSpkIfEditor()) return;
            // imaginary speakers only take part in VBAP
            const auto old = spk.size();
            if (wordIs("clear")) {
                spk.erase(std::remove_if(spk.begin(), spk.end(), [](const Spk3D& s) { return s.imaginary; }), spk.end());
            } else if (argc >= 2 && argv[0].a_type == A_FLOAT && argv[1].a_type == A_FLOAT &&
                       static_cast<int>(spk.size()) < gramsci::amb::kMaxSpeakers) {
                spk.push_back({sphere::wrap180(num(0)), std::clamp(num(1), -90.0f, 90.0f), 1.0f, true,
                               argc >= 3 ? std::clamp(num(2, 1.0f), 0.0f, 1.0f) : 1.0f, ""});
            } else {
                pd_error(this, "gr.spat.3d: imaginary takes clear, or azimuth, elevation and an optional gain");
                return;
            }
            if (spk.size() == old) return;
            hull_dirty = true;
            redraw();
            if (output) {
                scene_.publishSpeakers(spk);
                if (law == Law::Vbap) emitAllGains();
            }
        } else if (sel == "law" && argc >= 1) {
            law = static_cast<Law>(gramsci::choiceIndex(argc, argv, {"dbap", "vbap"}, static_cast<int>(law)));
            fallback_warned = false;
            redraw();
            if (output) emitAllGains();
            else updateVbapStatus(false);
        } else if ((sel == "rolloff" || sel == "blur" || sel == "att") && argc >= 1) {
            if (sel == "rolloff") rolloff = std::clamp(num(0), 0.0f, 48.0f);
            else if (sel == "blur") blur = std::clamp(num(0), 0.0f, 4.0f);
            else att = std::clamp(num(0), 0.0f, 48.0f);
            redraw();
            if (output) emitAllGains();
        } else if (sel == "output" || sel == "coords" || sel == "mode") {
            OutputMode next = out_mode;
            if (argc == 0) next = static_cast<OutputMode>((static_cast<int>(out_mode) + 1) % 3);
            else if (wordIs("engine")) next = OutputMode::Engine;
            else if (wordIs("xyz") || wordIs("cart") || (argv[0].a_type == A_FLOAT && num(0) == 1.0f)) next = OutputMode::Xyz;
            else if (wordIs("polar") || (argv[0].a_type == A_FLOAT && num(0) == 0.0f)) next = OutputMode::Polar;
            else if (argv[0].a_type == A_FLOAT && num(0) == 2.0f) next = OutputMode::Engine;
            out_mode = next;
            redraw();
            if (output) {
                for (int i = 0; i < count(); ++i) {
                    if (out_mode == OutputMode::Engine) emitActive(i);
                    if (src[static_cast<size_t>(i)].active) {
                        emitPosition(i);
                        if (out_mode == OutputMode::Engine) emitSpread(i);
                    }
                }
            }
        } else if (sel == "view" && argc >= 1) {
            if (words[0].raw == "top") cam.setPreset(sphere::ViewPreset::Top);
            else if (words[0].raw == "front") cam.setPreset(sphere::ViewPreset::Front);
            else if (words[0].raw == "side") cam.setPreset(sphere::ViewPreset::Side);
            else cam.setPreset(sphere::ViewPreset::View3D);
            redraw();
            if (output) emitCamera();
        } else if (sel == "cam" && argc >= 2) {
            cam.preset = sphere::ViewPreset::View3D;
            cam.ortho = false;
            cam.yaw = sphere::wrap180(num(0));
            cam.pitch = std::clamp(num(1), -89.9f, 89.9f);
            redraw();
            if (output) emitCamera();
        } else if (sel == "extent" && argc >= 1) {
            extent = std::clamp(num(0, 1.25f), kMinExtent, kMaxExtent);
            redraw();
        } else if (sel == "zoomslider") {
            zoom_slider = flag(zoom_slider);
            zoom.hover = false;
            redraw();
        } else if (sel == "trail") {
            show_trail = flag(show_trail);
            for (auto& t : trails) t.clear();
            redraw();
        } else if (sel == "traillen" && argc >= 1) {
            trail_len = std::clamp(static_cast<int>(num(0, static_cast<float>(kTrail))), 2, kMaxTrail);
            for (auto& t : trails)
                while (t.size() > static_cast<size_t>(trail_len)) t.pop_front();
            redraw();
        } else if (sel == "rings") {
            show_rings = flag(show_rings);
            redraw();
        } else if (sel == "levels") {
            show_levels = flag(show_levels);
            redraw();
        } else if (sel == "droplines") {
            show_droplines = flag(show_droplines);
            redraw();
        } else if (sel == "spokes") {
            show_spokes = flag(show_spokes);
            redraw();
        } else if (sel == "head") {
            show_head = flag(show_head);
            redraw();
        } else if (sel == "labels") {
            show_labels = flag(show_labels);
            redraw();
        } else if (sel == "particles") {
            show_particles = flag(show_particles);
            redraw();
        } else if (sel == "showsrc") {
            show_src = flag(show_src);
            redraw();
        } else if (sel == "showspk") {
            show_spk = flag(show_spk);
            redraw();
        } else if (sel == "pscale" && argc >= 1) {
            pscale = std::clamp(num(0, 1.0f), 0.2f, 8.0f);
            redraw();
        } else if (sel == "pcolor" || sel == "psize") {
            const int a = gramsci::choiceIndex(argc, argv, {"none", "amp", "rate", "dur", "pos", "azi", "el", "rho"},
                                               sel == "pcolor" ? pcolor_by : psize_by);
            (sel == "pcolor" ? pcolor_by : psize_by) = a;
            redraw();
        } else if (sel == "dump") {
            Atoms sa;
            for (const auto& sp : spk) if (!sp.imaginary) sa.f(sp.az).f(sp.el).f(sp.r);
            outletAnything(OutInfo, gensym("speakers3d"), static_cast<int>(sa.v.size()), sa.v.data());
            for (const auto& sp : spk) {
                if (!sp.imaginary) continue;
                Atoms im;
                im.f(sp.az).f(sp.el).f(sp.gain);
                outletAnything(OutInfo, gensym("imaginary"), static_cast<int>(im.v.size()), im.v.data());
            }
            Atoms sr;
            for (const auto& s : src) sr.f(s.az).f(s.el).f(s.r).f(s.spread);
            outletAnything(OutInfo, gensym("sources"), static_cast<int>(sr.v.size()), sr.v.data());
            emitCamera();
        } else if (sel == "size" && argc >= 2) {
            setSize(num(0), num(1));
        } else if ((sel == "fps" || sel == "guifps") && argc >= 1) {
            fps = std::clamp(num(0, 30.0f), 1.0f, 120.0f);
            setGuiFps(fps);
        } else if (sel == "dark") {
            clearThemeName();
            st.palette(flag(st.dark));
            redraw();
        } else if (sel == "collapsed") {
            const bool col = argc == 0 ? st.expanded : atom_getfloat(&argv[0]) != 0.0f;
            plane::setExpanded(*this, st, !col);
            return;
        } else if (sel == "expanded") {
            const bool exp = argc == 0 ? !st.expanded : atom_getfloat(&argv[0]) != 0.0f;
            plane::setExpanded(*this, st, exp);
            return;
        } else if (st.message(sel, argc, argv)) {
            redraw();
        } else {
            pd_error(this, "gr.spat.3d: no method for '%s'", sel.c_str());
        }
    }

    // ------------------------------------------------------------------ state & properties
    // speakers, sources and selection: what presets store
    void writeContent(StateWriter& w) {
        if (!scene_.hasEditor()) {
            if (spk_layout != "custom") {
                w.msg("set", Atoms().s("layout").s(spk_layout));
            } else {
                Atoms sp;
                sp.s("speakers3d");
                for (const auto& s : spk) if (!s.imaginary) sp.f(s.az).f(s.el).f(s.r);
                w.msg("set", sp);
            }
            w.msg("set", Atoms().s("imaginary").s("clear"));
            for (const auto& s : spk) {
                if (!s.imaginary) continue;
                w.msg("set", Atoms().s("imaginary").f(s.az).f(s.el).f(s.gain));
            }
        }
        Atoms sources;
        sources.s("sources");
        for (const auto& s : src) sources.f(s.az).f(s.el).f(s.r).f(s.spread);
        w.msg("set", sources);
        for (size_t i = 0; i < src.size(); ++i) {
            if (!src[i].active) w.msg("set", Atoms().s("active").f(static_cast<float>(i)).f(0.0f));
            if (!src[i].name.empty()) {
                w.msg("set", Atoms().s("name").f(static_cast<float>(i)).words(src[i].name));
            }
        }
        if (!scene_.hasEditor() && !spk_route.empty()) {
            Atoms rt;
            rt.s("route");
            for (int c : spk_route) rt.f(static_cast<float>(c));
            w.msg("set", rt);
        }
        w.msg("set", Atoms().s("select").f(static_cast<float>(selected)));
    }

    // the patch also keeps the point of view
    void saveState(StateWriter& w) {
        writeContent(w);
        static const char* const kViews[4] = {"3d", "top", "front", "side"};
        if (cam.preset == sphere::ViewPreset::View3D) w.msg("set", Atoms().s("cam").f(cam.yaw).f(cam.pitch));
        else w.msg("set", Atoms().s("view").s(kViews[static_cast<int>(cam.preset)]));
    }

    void savePreset(StateWriter& w) { writeContent(w); }
    int sources_before_recall = 0;
    void presetBegin() { sources_before_recall = count(); }
    void presetOutput() { listChanged(sources_before_recall, true); }
    bool savesProperty(const std::string& m) const {
        return m != "set_sources3d" && m != "set_speakers3d" && m != "set_count" && m != "set_select" &&
               m != "set_view";
    }

    std::string propertyArgName(const std::string& m) const {
        if (m == "set_count") return "sources";
        if (m == "set_sources3d" || m == "set_select") return "";
        return m.rfind("set_", 0) == 0 ? m.substr(4) : m;
    }

    void declareProperties(PropertyBuilder& b) {
        if (!b.state) {
            declared_src = sourceText();
            declared_spk = speakerText();
        }
        const std::string sc = scene_pending_ ? pending_scene_ : (scene_.scene_name.empty() ? "none" : scene_.scene_name);
        b.section("Sources");
        b.addText("Sources (az el r spread)", "set_sources3d", declared_src.c_str());
        b.addInt("Number of sources", "set_count", count(), 1, kMaxSources);
        b.addInt("Selected source", "set_select", selected, 0, kMaxSources - 1);

        b.section("Panning");
        b.addText("Speakers (layout or az el r)", "set_speakers3d", declared_spk.c_str());
        b.addText("Scene (name or none)", "set_scene", sc.c_str());
        b.addCombo("Law", "set_law", static_cast<int>(law), {"dbap", "vbap"});
        b.addFloat("DBAP rolloff (dB)", "set_rolloff", rolloff, 0.0f, 48.0f);
        b.addFloat("DBAP blur", "set_blur", blur, 0.0f, 4.0f);
        b.addFloat("Distance attenuation (dB)", "set_att", att, 0.0f, 48.0f);

        b.section("View");
        b.addText("Label", "set_label", st.label.c_str());
        b.addCombo("Output", "set_output", static_cast<int>(out_mode), {"polar", "xyz", "engine"});
        b.addCombo("View preset", "set_view", static_cast<int>(cam.preset), {"3d", "top", "front", "side"});
        b.addFloat("Extent", "set_extent", extent, kMinExtent, kMaxExtent);
        b.addBool("Zoom slider", "set_zoomslider", zoom_slider);
        b.addBool("Speaker levels", "set_levels", show_levels);
        b.addBool("Drop lines", "set_droplines", show_droplines);
        b.addBool("Spokes", "set_spokes", show_spokes);
        b.addBool("Listener head", "set_head", show_head);
        b.addBool("Labels", "set_labels", show_labels);
        b.addBool("Show sources", "set_showsrc", show_src);
        b.addBool("Show loudspeakers", "set_showspk", show_spk);
        b.addBool("Scene particles", "set_particles", show_particles);
        b.addCombo("Grain colour by", "set_pcolor", pcolor_by, {"none", "amp", "rate", "dur", "pos", "azi", "el", "rho"});
        b.addCombo("Grain size by", "set_psize", psize_by, {"none", "amp", "rate", "dur", "pos", "azi", "el", "rho"});
        b.addFloat("Grain size", "set_pscale", pscale, 0.2f, 8.0f);
        b.addBool("Trails", "set_trail", show_trail);
        b.addInt("Trail length (points)", "set_traillen", trail_len, 2, kMaxTrail);
        b.addBool("Distance rings", "set_rings", show_rings);
        b.addBool("Header", "set_header", st.showHeader);
        b.addBool("Collapsed", "set_collapsed", !st.expanded);
        b.addBool("Control bar", "set_bar", st.showBar);
        b.addFloat("GUI fps", "set_fps", fps, 1.0f, 120.0f);

        b.section("Colors");
        themeProperty(b);
        st.colorProperties(b);
    }

    // The 0.9.3 native panel calls this from the interface thread: the outputs go through a clock
    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || std::string(method).rfind("set_", 0) != 0) return;
        const std::string m = std::string(method).substr(4);
        gramsci::StateLock lk(stateMutex());
        if (m == "label") { st.label = gramsci::atomsToText(argc, argv); redraw(); return; }
        if (argc < 1) return;
        const int old = count();
        bool changed = false;
        if (m == "sources3d" || m == "speakers3d") {
            const std::string text = gramsci::atomsToText(argc, argv);
            std::string& declared = m == "sources3d" ? declared_src : declared_spk;
            if (text == declared) return;      // an untouched field
            handle(m, argc, argv, false);
            declared = text;
            changed = true;
        } else if (m == "count") {
            setCount(static_cast<int>(atom_getfloat(&argv[0])), false);
            changed = count() != old;
        } else if (m == "output") {
            const int idx = gramsci::choiceIndex(argc, argv, {"polar", "xyz", "engine"}, static_cast<int>(out_mode));
            const OutputMode next = static_cast<OutputMode>(idx);
            changed = next != out_mode;
            out_mode = next;
        } else if (m == "view") {
            static const char* kViews[4] = {"3d", "top", "front", "side"};
            const int idx = gramsci::choiceIndex(argc, argv, {"3d", "top", "front", "side"},
                                                 static_cast<int>(cam.preset));
            t_atom a;
            SETSYMBOL(&a, gensym(kViews[idx]));
            handle("view", 1, &a, false);
        } else if (m == "select") {
            selectSource(static_cast<int>(atom_getfloat(&argv[0])), false);
        } else if (m == "scene") {
            const std::string txt = gramsci::atomsToText(argc, argv);
            const std::string cur = scene_.scene_name.empty() ? "none" : scene_.scene_name;
            if (restoringState()) {
                scene_pending_ = false;
                scene_particles_.clear();
                scene_.setScene(txt, hdr.canvas, false);
            } else if (txt != cur) {
                pending_scene_ = txt;
                scene_pending_ = true;
                clock_delay(output_clock, 0.0);
            }
            return;
        } else {
            const Law before = law;
            const float r0 = rolloff, b0 = blur, a0 = att;
            handle(m, argc, argv, false);
            changed = law != before || rolloff != r0 || blur != b0 || att != a0;
        }
        if (changed) {
            pending_clear = std::max(pending_clear, old);
            clock_delay(output_clock, 0.0);
        }
    }

    static void loadbangMethod(GrSpat3d* self, t_floatarg action) {
        if (static_cast<int>(action) != 0) return;
        gramsci::StateLock lk(self->stateMutex());
        self->onBang(0);
    }
};

extern "C" void setup_gr0x2espat0x2e3d(void) {
    GrSpat3d::registerClass("gr.spat.3d");
    class_addmethod(GrSpat3d::pdClass(), reinterpret_cast<t_method>(&GrSpat3d::loadbangMethod),
                    gensym("loadbang"), A_DEFFLOAT, 0);
}
