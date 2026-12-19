/**
 * @file pan2d_ctl.cpp
 * @brief gr.spat.2d (alias gr.pan2d_ctl): any number of sources panned on a plane over any number of speakers (control only)
 *
 * Outputs the position of each source (cartesian or polar) and its gain for every speaker, with three panning
 * laws: DBAP (distance based, for irregular layouts), 2D VBAP and equal power pairwise panning.
 *
 * Coordinates: x to the right, y to the front; the reference circle has radius 1. Polar coordinates follow the
 * ambisonic convention (IEM, shoat): azimuth in degrees, 0 at the front, positive counter-clockwise (left).
 */

#include "gramsci.hpp"
#include "gr_panlaw.h"
#include "gr_plane.h"
#include "gr_scene.h"
#include "gr_spk.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

namespace plane = gramsci::plane;
using plane::kPi;
constexpr int kMaxSources = 1024, kMaxSpeakers = 64;
constexpr int kTrail = 48, kMaxTrail = 1000;      // trail points per source: default and limit
constexpr float kMinExtent = 0.25f, kMaxExtent = 100.0f;

enum class Law { Dbap, Vbap, Pair };
const char* const kLawNames[3] = {"dbap", "vbap", "pair"};
enum class OutputMode { Cart = 0, Polar = 1, Engine = 2 };

float wrap180(float a) {
    a = std::fmod(a + 180.0f, 360.0f);
    if (a < 0.0f) a += 360.0f;
    return a - 180.0f;
}
float azimuthOf(float x, float y) {
    if (x == 0.0f && y >= 0.0f) return 0.0f;   // never -0
    return std::atan2(-x, y) * 180.0f / kPi;
}
void fromPolar(float az, float dist, float& x, float& y) {
    const float a = az * kPi / 180.0f;
    x = -dist * std::sin(a);
    y = dist * std::cos(a);
    if (std::abs(x) < 1e-6f) x = 0.0f;
    if (std::abs(y) < 1e-6f) y = 0.0f;
}

}  // namespace

class GrPan2d : public gramsci::Object<GrPan2d> {
public:
    using Color = gramsci::Color;
    using Point = plane::Point;
    // its graphical interface can be turned off to edit the arguments (right-click > Open)
    static constexpr bool editsArguments() { return true; }

    enum OutletIdx { OutPos = 0, OutGains = 1, OutInfo = 2 };
    enum class Drag { None, Source, Radius, Speaker, FieldA, FieldB, FieldR, Zoom };
    enum Item { BandPrev, Readout, BandNext, FieldA, FieldB, FieldR, LawName, Edit, Add, Remove };

    std::vector<Point> src;
    std::vector<float> src_z;             // preserved 3D elevation height when used with 3D/scenes/engine
    std::vector<bool> src_active;         // removed sources keep their slot and go silent
    std::vector<Point> spk;               // r unused
    std::vector<float> spk_el;            // speaker elevation in degrees (for elevated-speaker check)
    std::vector<int> spk_route;           // optional channel mapping from gr.spat.speakers / route msg
    bool elevated_warned = false;
    std::vector<Point> initial_src, initial_spk;
    std::vector<std::deque<std::pair<float, float>>> trails;
    int selected = 0;
    Law law = Law::Dbap;
    float rolloff = 6.0f;                 // DBAP: dB per doubling of distance
    float blur = 0.1f;                    // DBAP: softens the peak at each speaker
    float att = 0.0f;                     // dB per doubling of distance outside the circle
    bool polar_view = false;
    OutputMode out_mode = OutputMode::Cart;
    bool polarOut() const { return out_mode == OutputMode::Polar; }
    float extent = 1.25f;                 // half width of the plane
    float initial_extent = 1.25f;
    bool zoom_slider = false;
    bool show_rings = true;               // numbered distance rings (extent >= 2)
    plane::ZoomSlider zoom;
    bool edit_speakers = false;
    bool show_trail = false;
    int trail_len = kTrail;
    bool show_levels = true;
    bool show_particles = true;
    bool show_spk = false;
    float fps = 30.0f;
    plane::Style st;
    std::string declared_src, declared_spk;

    Drag drag = Drag::None;
    Point drag_start;
    int drag_index = -1;
    float press_x = 0.0f, press_y = 0.0f;
    bool constrain = false;
    plane::Hit hover;
    plane::ClickTimer clicks;

    t_clock* output_clock = nullptr;
    int pending_clear = 0;

    gramsci::scene::Client scene_;
    gramsci::scene::LinkSync link_sync_;
    std::vector<gramsci::spk::Speaker> scene_spk;
    std::unordered_map<std::string, std::vector<gramsci::scene::Particle>> scene_particles_;
    bool spk_explicit_ = false;
    bool src_explicit_ = false;
    bool restored_keep_ = false;
    bool spk_rejected_warned = false;
    std::string pending_scene_;
    bool scene_pending_ = false;

    ~GrPan2d() {
        link_sync_.stop();
        scene_.shutdown();
        if (output_clock) clock_free(output_clock);
    }

    std::vector<gramsci::spk::Speaker> toSpkList() const {
        std::vector<gramsci::spk::Speaker> out;
        out.reserve(spk.size());
        for (size_t i = 0; i < spk.size(); ++i) {
            gramsci::spk::Speaker s;
            const float el = elOfSpk(i);
            const float h = std::hypot(spk[i].x, spk[i].y);
            const float c = std::cos(el * kPi / 180.0f);
            const float r3 = (c > 1e-4f) ? (h / c) : h;
            s.az = gramsci::spk::wrap180(azimuthOf(spk[i].x, spk[i].y));
            s.el = el;
            s.r = std::clamp(r3, 0.05f, gramsci::spk::kMaxRadius);
            if (i < spk_route.size()) s.channel = spk_route[i];
            out.push_back(std::move(s));
        }
        return out;
    }

    gramsci::spk::Source srcTo3D(int i) const {
        gramsci::spk::Source d;
        const Point& p = src[static_cast<size_t>(i)];
        gramsci::spk::worldToSpherical(p.x, p.y, zOf(i), d.az, d.el, d.r);
        d.r = std::clamp(d.r, 0.0f, gramsci::spk::kMaxRadius);
        d.spread = std::clamp(p.r, 0.0f, 1.0f);
        d.active = isActive(i);
        d.name = p.name;
        return d;
    }

    std::vector<gramsci::spk::Source> toSrcList() const {
        std::vector<gramsci::spk::Source> out;
        out.reserve(src.size());
        for (int i = 0; i < count(); ++i) out.push_back(srcTo3D(i));
        return out;
    }

    void applySceneSpeakers() {
        std::vector<Point> nextSpk;
        std::vector<float> nextEl;
        std::vector<int> nextRoute;
        bool customRoute = false;
        int realIdx = 0;
        for (const auto& s : scene_spk) {
            if (s.imaginary) continue;
            const float dist2d = s.r * std::cos(s.el * kPi / 180.0f);
            nextSpk.push_back(at(s.az, dist2d));
            nextEl.push_back(s.el);
            const int ch = s.channel >= 0 ? s.channel : realIdx;
            if (s.channel >= 0 && s.channel != realIdx) customRoute = true;
            nextRoute.push_back(ch);
            ++realIdx;
        }
        if (nextSpk.empty()) return;
        spk = std::move(nextSpk);
        spk_el = std::move(nextEl);
        if (customRoute) spk_route = std::move(nextRoute);
        else spk_route.clear();
        elevated_warned = false;
        warnElevatedIfNeeded();
        syncVectors();
        redraw();
    }

    bool rejectSpkIfEditor() {
        if (scene_.joined() && scene_.hasEditor() && !restoringState()) {
            if (!spk_rejected_warned) {
                spk_rejected_warned = true;
                pd_error(this, "gr.spat.2d: speakers in scene '%s' are managed by gr.spat.speakers",
                         scene_.scene_name.c_str());
            }
            return true;
        }
        return false;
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
            unit = 1.0f;
            subCh = -1;
            out = toSpkList();
        };
        cb.getSources = [this](std::vector<gramsci::spk::Source>& out) {
            out = toSrcList();
        };
        cb.onSpkFull = [this](const std::vector<gramsci::spk::Speaker>& list, float, int) {
            scene_spk = list;
            applySceneSpeakers();
        };
        cb.onSpkOne = [this](int idx, const gramsci::spk::Speaker& s) {
            if (idx < 0 || idx >= static_cast<int>(scene_spk.size())) return;
            scene_spk[static_cast<size_t>(idx)] = s;
            applySceneSpeakers();
        };
        cb.onSrcFull = [this](const std::vector<gramsci::spk::Source>& list) {
            if (list.empty()) return;
            const size_t n = std::min(list.size(), static_cast<size_t>(kMaxSources));
            src.resize(n);
            src_z.resize(n);
            src_active.resize(n);
            trails.resize(n);
            for (size_t i = 0; i < n; ++i) {
                float x = 0.0f, y = 0.0f, z = 0.0f;
                gramsci::spk::sphericalToWorld(list[i].az, list[i].el, list[i].r, x, y, z);
                src[i].x = x;
                src[i].y = y;
                src[i].r = list[i].spread;
                src[i].name = list[i].name;
                src_z[i] = z;
                src_active[i] = list[i].active;
            }
            if (!isActive(selected)) {
                const int fa = firstActive();
                selected = fa >= 0 ? fa : 0;
            } else {
                selected = std::clamp(selected, 0, count() - 1);
            }
            redraw();
        };
        cb.onSrcOne = [this](int idx, float az, float el, float r, float spread, bool active, float,
                              const std::string&) {
            if (idx < 0 || idx >= count()) return;
            syncVectors();
            float x = 0.0f, y = 0.0f, z = 0.0f;
            gramsci::spk::sphericalToWorld(az, el, r, x, y, z);
            src[static_cast<size_t>(idx)].x = x;
            src[static_cast<size_t>(idx)].y = y;
            src[static_cast<size_t>(idx)].r = spread;
            src_z[static_cast<size_t>(idx)] = z;
            src_active[static_cast<size_t>(idx)] = active;
            remember(idx);
            if (!isActive(selected)) {
                const int fa = firstActive();
                if (fa >= 0) selected = fa;
            }
            redraw();
        };
        cb.onSrcActive = [this](int idx, bool active) {
            if (idx < 0 || idx >= count()) return;
            syncVectors();
            src_active[static_cast<size_t>(idx)] = active;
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
            syncVectors();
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
        scene_.init(gramsci::scene::Role::View2D, std::move(cb));
        if (!initialScene.empty()) scene_.setScene(initialScene, hdr.canvas, true);
    }

    void onTheme(const gramsci::theme::Theme& t) { st.theme(t); }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        int ns = static_cast<int>(p.getPositionalFloat(0, 1.0f));
        const int nspk = static_cast<int>(p.getPositionalFloat(1, 0.0f));
        ns = static_cast<int>(p.getFloat("sources", static_cast<float>(ns)));
        src = ring(std::clamp(ns, 1, kMaxSources));

        spk = layoutByName("quad");
        if (nspk > 0) spk = speakerRing(nspk, 180.0f / static_cast<float>(nspk));
        const auto spec = p.getValues("speakers");
        if (!spec.empty()) parseSpeakers(spec, spk);
        const auto pos = p.getValues("speakerpos");
        if (!pos.empty()) parseSpeakerPos(pos, spk);
        const auto pos3d = p.getValues("speakers3d");
        if (!pos3d.empty()) parseSpeakers3D(pos3d, spk);
        const auto state = p.getValues("srcpos positions");
        if (!state.empty()) parseSources(state, src);

        const std::string l = p.getString("law", "dbap");
        for (int i = 0; i < 3; ++i)
            if (l == kLawNames[i]) law = static_cast<Law>(i);
        rolloff = std::clamp(p.getFloat("rolloff", rolloff), 0.0f, 48.0f);
        blur = std::clamp(p.getFloat("blur", blur), 0.0f, 4.0f);
        att = std::clamp(p.getFloat("att", att), 0.0f, 48.0f);
        const std::string coords = p.getString("coords mode", "cart");
        const bool coordsPolar = coords == "polar";
        const std::string om = p.getString("output", coordsPolar ? "polar" : "cart");
        out_mode = om == "engine" ? OutputMode::Engine : (om == "polar" ? OutputMode::Polar : OutputMode::Cart);
        polar_view = p.getString("view", coordsPolar || out_mode == OutputMode::Polar ? "polar" : "cart") == "polar";
        syncVectors();
        warnElevatedIfNeeded();
        extent = std::clamp(p.getFloat("extent", extent), kMinExtent, kMaxExtent);
        initial_extent = extent;
        zoom_slider = p.getBool("zoomslider", false);
        show_rings = p.getBool("rings", true);
        show_trail = p.getBool("trail", false);
        trail_len = std::clamp(static_cast<int>(p.getFloat("traillen", static_cast<float>(kTrail))), 2, kMaxTrail);
        show_levels = p.getBool("levels", true);
        show_particles = p.getBool("particles", true);
        show_spk = p.getBool("showspk", false);
        edit_speakers = p.getBool("editspeakers", false);
        fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);

        selected = std::clamp(static_cast<int>(p.getFloat("select", 0.0f)), 0, count() - 1);
        initial_src = src;
        initial_spk = spk;
        trails.assign(src.size(), {});

        const float size = p.getFloat("size", 0.0f);
        const float w = p.getFloat("width w", size > 0.0f ? size : 300.0f);
        setSize(w, p.getFloat("height h", size > 0.0f ? size : w + 40.0f));
        st.expandedH = std::max(height(), 80);
        if (!st.expanded) setSize(width(), static_cast<int>(plane::kHeaderH));
        setResizable(true, 80, static_cast<int>(plane::kHeaderH), false);

        st.palette(p.getBool("dark", true) && !p.getBool("light", false));
        st.label = "gr.spat.2d";
        st.flagsFrom(p);
        useTheme(p);
        if (st.colorsFrom(p)) markManualColors();

        output_clock = clock_new(this, reinterpret_cast<t_method>(&GrPan2d::onOutputClock));
        spk_explicit_ = p.positionalCount() > 1 || p.has("speakers") || p.has("speakerpos") || p.has("speakers3d") ||
                        p.has("layout");
        src_explicit_ = p.positionalCount() > 0 || p.has("sources") || p.has("srcpos") || p.has("positions");
        initScene(p.getString("scene", ""));
        createInlets(4);
        createOutlets(3);
        link_sync_.start(&hdr.pd, hdr.canvas, OutInfo, hdr.out[OutInfo], &scene_);
    }

    // ------------------------------------------------------------------ model
    int count() const { return static_cast<int>(src.size()); }

    void syncVectors() {
        src_active.resize(src.size(), true);
        src_z.resize(src.size(), 0.0f);
        trails.resize(src.size());
        spk_el.resize(spk.size(), 0.0f);
    }

    int activeCount() const {
        int n = 0;
        for (size_t i = 0; i < src.size(); ++i)
            if (i >= src_active.size() || src_active[i]) ++n;
        return n;
    }

    bool isActive(int i) const {
        if (i < 0 || i >= count()) return false;
        return static_cast<size_t>(i) >= src_active.size() || src_active[static_cast<size_t>(i)];
    }

    int firstActive(int exclude = -1) const {
        for (int i = 0; i < count(); ++i)
            if (i != exclude && isActive(i)) return i;
        return -1;
    }

    int nextActiveFrom(int start, int dir) const {
        const int n = count();
        if (n <= 0) return -1;
        for (int step = 1; step <= n; ++step) {
            const int i = (start + dir * step % n + n) % n;
            if (isActive(i)) return i;
        }
        return -1;
    }

    float zOf(int i) const {
        return (i >= 0 && static_cast<size_t>(i) < src_z.size()) ? src_z[static_cast<size_t>(i)] : 0.0f;
    }

    float elOfSpk(size_t i) const { return i < spk_el.size() ? spk_el[i] : 0.0f; }

    void warnElevatedIfNeeded() {
        if (law == Law::Dbap) return;
        bool hasElev = false;
        for (size_t i = 0; i < spk.size(); ++i)
            if (std::abs(elOfSpk(i)) > gramsci::spk::kPlaneElevation) { hasElev = true; break; }
        if (hasElev && !elevated_warned) {
            elevated_warned = true;
            pd_error(this, "gr.spat.2d: ignoring speakers outside the horizontal plane in %s mode",
                     kLawNames[static_cast<int>(law)]);
        }
    }

    static Point at(float az, float dist) {
        Point p;
        fromPolar(az, dist, p.x, p.y);
        return p;
    }

    // n sources evenly spaced, the first one in front
    static std::vector<Point> ring(int n) {
        std::vector<Point> v;
        for (int i = 0; i < n; ++i) v.push_back(at(wrap180(-360.0f * static_cast<float>(i) / static_cast<float>(n)), 0.6f));
        return v;
    }

    // speakers clockwise from `offset`, e.g. ring 4 at 45: front left, front right, rear right, rear left
    static std::vector<Point> speakerRing(int n, float offset) {
        n = std::clamp(n, 1, kMaxSpeakers);
        std::vector<Point> v;
        for (int i = 0; i < n; ++i) v.push_back(at(wrap180(offset - 360.0f * static_cast<float>(i) / static_cast<float>(n)), 1.0f));
        return v;
    }

    // The layouts of the shared table (gr_spk.h) that are flat. On the plane, hexa and octo are clockwise rings.
    static std::vector<Point> layoutByName(const std::string& name) {
        if (name == "hexa") return speakerRing(6, 30.0f);
        if (name == "octo") return speakerRing(8, 22.5f);
        std::string key = name == "lcr" ? "3.0" : (name == "surround" ? "5.0" : name);
        const bool flat = name == "stereo" || name == "lcr" || name == "quad" || name == "5.0" || name == "5.1" ||
                          name == "surround" || name == "7.0" || name == "7.1" || name == "hexagon" || name == "octagon";
        std::vector<gramsci::spk::LayoutSpeaker> table;
        std::vector<Point> v;
        if (flat && gramsci::spk::layoutTable(key, 30.0, table))
            for (const auto& s : table) v.push_back(at(static_cast<float>(s.az), 1.0f));
        return v;
    }

    // layout name | ring <n> [offset] | azimuths
    bool parseSpeakers(const std::vector<gramsci::AtomValue>& in, std::vector<Point>& out) {
        if (in.empty()) return false;
        // 5, 7, 5.1 and 7.1 are layout names that Pd reads as numbers
        const std::string& word = in[0].raw;
        if (in.size() == 1 && (in[0].is_symbol || word == "5" || word == "7" || word == "5.1" || word == "7.1")) {
            auto v = layoutByName(word == "5" ? std::string("5.0") : (word == "7" ? std::string("7.0") : word));
            if (!v.empty()) { out = v; spk_el.assign(out.size(), 0.0f); elevated_warned = false; return true; }
        }
        if (in[0].is_symbol && in[0].raw == "ring" && in.size() >= 2 && !in[1].is_symbol && in[1].f >= 1.0f) {
            const int n = std::min(static_cast<int>(in[1].f), kMaxSpeakers);
            out = speakerRing(n, in.size() >= 3 ? in[2].f : 180.0f / static_cast<float>(n));
            spk_el.assign(out.size(), 0.0f);
            elevated_warned = false;
            return true;
        }
        std::vector<Point> v;
        for (const auto& a : in) {
            if (a.is_symbol) {
                pd_error(this, "gr.spat.2d: speakers takes a layout (stereo lcr quad 5.0 hexa octo), ring <n> or azimuths");
                return false;
            }
            if (static_cast<int>(v.size()) < kMaxSpeakers) v.push_back(at(a.f, 1.0f));
        }
        out = v;
        spk_el.assign(out.size(), 0.0f);
        elevated_warned = false;
        return true;
    }

    // <azimuth> <elevation> <distance> ... (projected onto the horizontal plane; elevation stored for VBAP/pair check)
    bool parseSpeakers3D(const std::vector<gramsci::AtomValue>& in, std::vector<Point>& out) {
        if (in.size() < 3 || in.size() % 3 != 0) {
            pd_error(this, "gr.spat.2d: speakers3d takes triples of azimuth, elevation and distance");
            return false;
        }
        std::vector<Point> v;
        std::vector<float> els;
        for (size_t i = 0; i + 2 < in.size() && static_cast<int>(v.size()) < kMaxSpeakers; i += 3) {
            const float el = std::clamp(in[i + 1].f, -90.0f, 90.0f);
            const float dist = std::max(0.0f, in[i + 2].f) * std::cos(el * kPi / 180.0f);
            v.push_back(at(in[i].f, dist));
            els.push_back(el);
        }
        out = v;
        spk_el = std::move(els);
        elevated_warned = false;
        return true;
    }

    // <azimuth> <distance> ...
    bool parseSpeakerPos(const std::vector<gramsci::AtomValue>& in, std::vector<Point>& out) {
        if (in.size() < 2 || in.size() % 2 != 0) {
            pd_error(this, "gr.spat.2d: speakerpos takes pairs of azimuth and distance");
            return false;
        }
        std::vector<Point> v;
        for (size_t i = 0; i + 1 < in.size() && static_cast<int>(v.size()) < kMaxSpeakers; i += 2)
            v.push_back(at(in[i].f, std::max(0.0f, in[i + 1].f)));
        out = v;
        spk_el.assign(out.size(), 0.0f);
        elevated_warned = false;
        return true;
    }

    // <x> <y> <spread> ...  (the state: always cartesian)
    bool parseSources(const std::vector<gramsci::AtomValue>& in, std::vector<Point>& out) {
        if (in.size() < 3 || in.size() % 3 != 0) {
            pd_error(this, "gr.spat.2d: sources takes a number, or triples of x, y and spread");
            return false;
        }
        std::vector<Point> v;
        for (size_t i = 0; i + 2 < in.size() && static_cast<int>(v.size()) < kMaxSources; i += 3) {
            Point p;
            if (v.size() < out.size()) p.name = out[v.size()].name;
            p.x = in[i].f;
            p.y = in[i + 1].f;
            p.r = std::max(0.0f, in[i + 2].f);
            v.push_back(p);
        }
        out = v;
        src_active.assign(out.size(), true);
        src_z.assign(out.size(), 0.0f);
        return true;
    }

    // <az> <el> <r> <spread> ...
    bool parseSources3D(const std::vector<gramsci::AtomValue>& in) {
        if (in.size() < 4 || in.size() % 4 != 0) {
            pd_error(this, "gr.spat.2d: sources3d takes quadruples of az el r spread");
            return false;
        }
        std::vector<Point> next;
        std::vector<float> nextZ;
        for (size_t i = 0; i + 3 < in.size() && static_cast<int>(next.size()) < kMaxSources; i += 4) {
            if (in[i].is_symbol || in[i + 1].is_symbol || in[i + 2].is_symbol || in[i + 3].is_symbol) return false;
            float x = 0.0f, y = 0.0f, z = 0.0f;
            gramsci::spk::sphericalToWorld(in[i].f, std::clamp(in[i + 1].f, -90.0f, 90.0f),
                                           std::max(0.0f, in[i + 2].f), x, y, z);
            Point p;
            if (next.size() < src.size()) p.name = src[next.size()].name;
            p.x = x;
            p.y = y;
            p.r = std::clamp(in[i + 3].f, 0.0f, 1.0f);
            next.push_back(p);
            nextZ.push_back(z);
        }
        src = std::move(next);
        src_z = std::move(nextZ);
        src_active.assign(src.size(), true);
        return true;
    }

    std::string sourceText() const {
        std::string s;
        char b[96];
        for (const auto& p : src) {
            std::snprintf(b, sizeof b, "%s%g %g %g", s.empty() ? "" : " ", static_cast<double>(p.x), static_cast<double>(p.y),
                          static_cast<double>(p.r));
            s += b;
        }
        return s;
    }

    std::string speakerText() const {
        std::string s;
        char b[32];
        for (const auto& p : spk) {
            std::snprintf(b, sizeof b, "%s%g", s.empty() ? "" : " ",
                          std::round(static_cast<double>(azimuthOf(p.x, p.y)) * 100.0) / 100.0);
            s += b;
        }
        return s;
    }

    // ------------------------------------------------------------------ panning
    std::vector<float> gains(const Point& s) const {
        namespace panlaw = gramsci::panlaw;
        const size_t m = spk.size();
        std::vector<float> g(m, 0.0f);
        if (m == 0) return g;
        const float rho = std::hypot(s.x, s.y);
        if (law == Law::Dbap) {
            std::vector<float> x(m), y(m);
            for (size_t i = 0; i < m; ++i) { x[i] = spk[i].x; y[i] = spk[i].y; }
            panlaw::dbap2D(x.data(), y.data(), nullptr, static_cast<int>(m), s.x, s.y, rolloff, blur + s.r, g.data());
        } else {
            panlaw::Circle circle;
            for (size_t i = 0; i < m; ++i)
                if (std::abs(elOfSpk(i)) <= gramsci::spk::kPlaneElevation)
                    circle.add(azimuthOf(spk[i].x, spk[i].y), static_cast<int>(i));
            if (circle.n == 0) {
                for (size_t i = 0; i < m; ++i) circle.add(azimuthOf(spk[i].x, spk[i].y), static_cast<int>(i));
            }
            circle.sort();
            panlaw::ring(circle, law == Law::Vbap, azimuthOf(s.x, s.y), s.r, rho, static_cast<int>(m), g.data());
        }
        if (att > 0.0f && rho > 1.0f) {
            const float k = std::pow(10.0f, -att * std::log2(rho) / 20.0f);
            for (auto& v : g) v *= k;
        }
        return g;
    }

    // ------------------------------------------------------------------ output
    void coordsOf(const Point& p, bool polar, float& a, float& b) const {
        if (polar) { a = azimuthOf(p.x, p.y); b = std::hypot(p.x, p.y); }
        else { a = p.x; b = p.y; }
    }

    void setCoords(Point& p, bool polar, float a, float b) const {
        if (polar) fromPolar(a, std::max(0.0f, b), p.x, p.y);
        else { p.x = a; p.y = b; }
    }

    // a source that no longer exists or is inactive is sent as silence
    void emitGains(int i) {
        std::vector<float> g = (i < count() && isActive(i)) ? gains(src[static_cast<size_t>(i)])
                                                            : std::vector<float>(spk.size(), 0.0f);
        std::vector<t_atom> a(g.size() + 1);
        SETFLOAT(&a[0], static_cast<t_float>(i));
        for (size_t k = 0; k < g.size(); ++k) SETFLOAT(&a[k + 1], g[k]);
        outletList(OutGains, static_cast<int>(a.size()), a.data());
    }

    void emitPosition(int i) {
        if (i < 0 || i >= count()) return;
        const Point& p = src[static_cast<size_t>(i)];
        if (out_mode == OutputMode::Engine) {
            float az = 0.0f, el = 0.0f, r = 0.0f;
            gramsci::spk::worldToSpherical(p.x, p.y, zOf(i), az, el, r);
            t_atom a[4];
            SETFLOAT(&a[0], static_cast<t_float>(i));
            SETFLOAT(&a[1], az);
            SETFLOAT(&a[2], el);
            SETFLOAT(&a[3], r);
            outletAnything(OutPos, gensym("pos"), 4, a);
            return;
        }
        float u, v;
        coordsOf(p, polarOut(), u, v);
        t_atom a[3];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], u);
        SETFLOAT(&a[2], v);
        outletList(OutPos, 3, a);
    }

    void emitActive(int i) {
        if (out_mode != OutputMode::Engine || i < 0 || i >= count()) return;
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], isActive(i) ? 1.0f : 0.0f);
        outletAnything(OutPos, gensym("active"), 2, a);
    }

    void emitCount() {
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(activeCount()));
        SETFLOAT(&a[1], static_cast<t_float>(spk.size()));
        outletAnything(OutInfo, gensym("count"), 2, a);
    }

    void emitSelect() {
        t_atom a;
        SETFLOAT(&a, static_cast<t_float>(selected));
        outletAnything(OutInfo, gensym("select"), 1, &a);
    }

    void emitSpread(int i) {
        if (i < 0 || i >= count()) return;
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], src[static_cast<size_t>(i)].r);
        outletAnything(OutInfo, gensym("spread"), 2, a);
        if (out_mode == OutputMode::Engine) outletAnything(OutPos, gensym("spread"), 2, a);
    }

    // right to left; `upto` also silences sources above the current count
    void emitAll(int upto = 0) {
        const int n = std::max(count(), upto);
        for (int i = 0; i < n; ++i) {
            emitGains(i);
            if (i < count()) {
                if (out_mode == OutputMode::Engine) emitActive(i);
                if (isActive(i)) {
                    emitPosition(i);
                    if (out_mode == OutputMode::Engine) {
                        t_atom a[2];
                        SETFLOAT(&a[0], static_cast<t_float>(i));
                        SETFLOAT(&a[1], src[static_cast<size_t>(i)].r);
                        outletAnything(OutPos, gensym("spread"), 2, a);
                    }
                }
            }
        }
    }

    void redraw() { repaint(gramsci::LAYER_MAIN); }

    void remember(int i) {
        if (!show_trail || i < 0 || i >= static_cast<int>(trails.size())) return;
        auto& t = trails[static_cast<size_t>(i)];
        const Point& p = src[static_cast<size_t>(i)];
        if (!t.empty() && std::hypot(t.back().first - p.x, t.back().second - p.y) < 0.02f) return;
        t.push_back({p.x, p.y});
        while (t.size() > static_cast<size_t>(trail_len)) t.pop_front();
    }

    void modify(int i, Point p, bool output) {
        if (i < 0 || i >= count()) return;
        syncVectors();
        p.r = std::clamp(p.r, 0.0f, 100.0f);
        p.x = std::clamp(p.x, -1000.0f, 1000.0f);
        p.y = std::clamp(p.y, -1000.0f, 1000.0f);
        Point& old = src[static_cast<size_t>(i)];
        const bool moved = p.x != old.x || p.y != old.y, spread = p.r != old.r;
        const bool renamed = p.name != old.name;
        if (!moved && !spread && !renamed) return;
        if (moved) remember(i);
        old = p;
        redraw();
        if (!output || (!moved && !spread) || !isActive(i)) return;
        const auto d = srcTo3D(i);
        scene_.publishSourceOne(i, d.az, d.el, d.r, d.spread, d.active);
        if (spread) emitSpread(i);
        emitGains(i);
        if (moved) emitPosition(i);
    }

    void listChanged(int old_count, bool output) {
        syncVectors();
        if (!isActive(selected)) {
            const int fa = firstActive();
            selected = fa >= 0 ? fa : 0;
        } else {
            selected = std::clamp(selected, 0, count() - 1);
        }
        trails.assign(src.size(), {});
        hover = {};
        redraw();
        if (!output) return;
        scene_.publishSources(toSrcList());
        emitSelect();
        emitAll(old_count);
    }

    void select(int i, bool output) {
        i = std::clamp(i, 0, count() - 1);
        if (!isActive(i)) {
            const int fa = firstActive();
            if (fa >= 0) i = fa;
        }
        const bool changed = i != selected;
        selected = i;
        redraw();
        if (output && changed) emitSelect();
    }

    void addSource(const Point& p, bool output, float z = 0.0f) {
        syncVectors();
        int reuse = -1;
        for (int i = 0; i < count(); ++i)
            if (!isActive(i)) { reuse = i; break; }
        if (reuse >= 0) {
            src[static_cast<size_t>(reuse)] = p;
            src_active[static_cast<size_t>(reuse)] = true;
            src_z[static_cast<size_t>(reuse)] = z;
            trails[static_cast<size_t>(reuse)].clear();
            selected = reuse;
            redraw();
            if (output) {
                scene_.publishSources(toSrcList());
                emitCount();
                emitSelect();
                emitActive(reuse);
                emitGains(reuse);
                emitPosition(reuse);
                if (out_mode == OutputMode::Engine) emitSpread(reuse);
            }
            return;
        }
        if (count() >= kMaxSources) {
            pd_error(this, "gr.spat.2d: at most %d sources", kMaxSources);
            return;
        }
        const int old = count();
        src.push_back(p);
        src_active.push_back(true);
        src_z.push_back(z);
        selected = count() - 1;
        listChanged(old, output);
    }

    void removeSource(int i, bool output) {
        if (activeCount() <= 1 || i < 0 || i >= count() || !isActive(i)) return;
        syncVectors();
        src_active[static_cast<size_t>(i)] = false;
        trails[static_cast<size_t>(i)].clear();
        const int prevSelected = selected;
        if (selected == i) {
            const int nxt = nextActiveFrom(i, 1);
            if (nxt >= 0) selected = nxt;
        }
        redraw();
        if (!output) return;
        scene_.publishSources(toSrcList());
        emitCount();
        if (selected != prevSelected) emitSelect();
        emitActive(i);
        emitGains(i);
    }

    void setCount(int n, bool output) {
        n = std::clamp(n, 1, kMaxSources);
        const int old = count();
        src_active.assign(src.size(), true);
        if (n == old) return;
        if (n < old) {
            src.resize(static_cast<size_t>(n));
            src_active.resize(static_cast<size_t>(n));
            src_z.resize(static_cast<size_t>(n));
        } else {
            const auto fill = ring(n);
            for (int i = old; i < n; ++i) {
                src.push_back(fill[static_cast<size_t>(i)]);
                src_active.push_back(true);
                src_z.push_back(0.0f);
            }
        }
        listChanged(old, output);
    }

    void speakersChanged(bool output) {
        spk_el.resize(spk.size(), 0.0f);
        warnElevatedIfNeeded();
        redraw();
        if (!output) return;
        scene_.publishSpeakers(toSpkList());
        emitCount();
        for (int i = 0; i < count(); ++i) emitGains(i);
    }

    // ------------------------------------------------------------------ geometry
    plane::Layout lay() const {
        return plane::layout(static_cast<float>(width()), static_cast<float>(height()), st, -extent, -extent, 2.0f * extent,
                             zoom_slider);
    }

    std::vector<plane::Slot> barSlots() const {
        const float fw = textWidth(polar_view ? "az -180" : "x -0.00", 8.0f) + 6.0f;
        const std::vector<plane::SlotSpec> left = {
            {BandPrev, 11.0f, 0.0f}, {Readout, textWidth("00/00", 8.0f) + 4.0f, 0.0f}, {BandNext, 11.0f, 0.0f},
            {FieldA, fw, 5.0f}, {FieldB, fw, 2.0f}, {FieldR, textWidth("r 0.00", 8.0f) + 6.0f, 2.0f},
            {LawName, textWidth("dbap", 8.0f) + 8.0f, 4.0f}};
        const std::vector<plane::SlotSpec> right = {{Edit, 14.0f, 6.0f}, {Add, 14.0f, 6.0f}, {Remove, 14.0f, 0.0f}};
        return plane::barLayout(static_cast<float>(width()), left, right);
    }

    plane::Hit hitActive(const plane::Layout& L, float x, float y) const {
        plane::Hit best;
        float bd = (plane::kHandle + 2.0f) * (plane::kHandle + 2.0f);
        for (int i = 0; i < count(); ++i) {
            if (!isActive(i)) continue;
            const float dx = x - L.sx(src[static_cast<size_t>(i)].x), dy = y - L.sy(src[static_cast<size_t>(i)].y);
            float d = dx * dx + dy * dy;
            if (i == selected) d *= 0.6f;
            if (d <= bd) { bd = d; best = {i, plane::Part::Body}; }
        }
        if (best.index >= 0) return best;
        auto onEdge = [&](int i) {
            if (!isActive(i)) return false;
            const Point& p = src[static_cast<size_t>(i)];
            const float rp = p.r * L.scale();
            return rp > plane::kHandle + 2.0f && std::abs(std::hypot(x - L.sx(p.x), y - L.sy(p.y)) - rp) <= 4.0f;
        };
        if (isActive(selected) && onEdge(selected)) return {selected, plane::Part::Edge};
        for (int i = count() - 1; i >= 0; --i)
            if (onEdge(i)) return {i, plane::Part::Edge};
        return best;
    }

    int hitSpeaker(const plane::Layout& L, float x, float y) const {
        for (int i = static_cast<int>(spk.size()) - 1; i >= 0; --i)
            if (std::abs(x - L.sx(spk[static_cast<size_t>(i)].x)) <= 9.0f && std::abs(y - L.sy(spk[static_cast<size_t>(i)].y)) <= 9.0f)
                return i;
        return -1;
    }

    bool inPlane(const plane::Layout& L, float y) const {
        return (L.headerH <= 0.0f || y > L.headerH) && (L.barH <= 0.0f || y < L.barY);
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        const plane::Layout L = lay();
        const bool shift = (mods & 1) != 0;
        const bool alt = plane::altDown(mods, isPlugDataBackend());
        const bool dbl = clicks.press(x, y);
        press_x = x;
        press_y = y;
        drag = Drag::None;
        constrain = shift;

        if (L.headerH > 0.0f && y <= L.headerH) {
            const float W = static_cast<float>(width());
            if (!st.expanded || plane::inCollapseBtn(W, x)) {
                plane::setExpanded(*this, st, !st.expanded);
            } else if (x >= W - textWidth("polar", 7.5f) - 28.0f) {
                setOutputMode(!polar_view, !polar_view ? OutputMode::Polar : OutputMode::Cart, true);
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

        if (edit_speakers) {
            if (rejectSpkIfEditor()) return;
            const int i = hitSpeaker(L, x, y);
            if (i >= 0 && alt) {
                if (spk.size() > 1) {
                    spk.erase(spk.begin() + i);
                    if (static_cast<size_t>(i) < spk_el.size()) spk_el.erase(spk_el.begin() + i);
                    elevated_warned = false;
                    speakersChanged(true);
                }
            } else if (i >= 0) {
                drag = Drag::Speaker;
                drag_index = i;
                drag_start = spk[static_cast<size_t>(i)];
            } else if (dbl && static_cast<int>(spk.size()) < kMaxSpeakers) {
                Point p;
                p.x = L.wx(x);
                p.y = L.wy(y);
                spk.push_back(p);
                spk_el.push_back(0.0f);
                elevated_warned = false;
                speakersChanged(true);
                drag = Drag::Speaker;
                drag_index = static_cast<int>(spk.size()) - 1;
                drag_start = p;
            }
            return;
        }

        const plane::Hit h = hitActive(L, x, y);
        if (h.part == plane::Part::Body) {
            if (alt) { removeSource(h.index, true); return; }
            select(h.index, true);
            if (dbl) {   // double click: closes the spread
                Point p = src[static_cast<size_t>(selected)];
                p.r = 0.0f;
                modify(selected, p, true);
                return;
            }
            drag = Drag::Source;
        } else if (h.part == plane::Part::Edge) {
            select(h.index, true);
            drag = Drag::Radius;
        } else {
            if (dbl) {
                Point p;
                p.x = L.wx(x);
                p.y = L.wy(y);
                addSource(p, true);
            }
            drag = Drag::Source;   // dragging empty space moves the selected source by the same amount
        }
        drag_index = selected;
        drag_start = src[static_cast<size_t>(selected)];
    }

    void pressBar(float x, bool dbl) {
        const int item = plane::slotAt(barSlots(), x);
        drag_index = selected;
        drag_start = src[static_cast<size_t>(selected)];
        switch (item) {
            case BandPrev: {
                const int p = nextActiveFrom(selected, -1);
                if (p >= 0) select(p, true);
                break;
            }
            case BandNext: {
                const int n = nextActiveFrom(selected, 1);
                if (n >= 0) select(n, true);
                break;
            }
            case FieldA: drag = Drag::FieldA; break;
            case FieldB: drag = Drag::FieldB; break;
            case FieldR:
                if (dbl) { Point p = drag_start; p.r = 0.0f; modify(selected, p, true); }
                else drag = Drag::FieldR;
                break;
            case LawName: setLaw(static_cast<Law>((static_cast<int>(law) + 1) % 3), true); break;
            case Edit: edit_speakers = !edit_speakers; hover = {}; redraw(); break;
            case Add: {
                Point p = drag_start;
                p.x = -p.x;          // the mirror image of the selected one, so that both stay visible
                if (std::abs(p.x) < 0.1f) p.x = 0.3f;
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
        const plane::Layout L = lay();
        if (drag == Drag::Zoom) {
            setExtent(zoom.draggedTo(L, y, kMinExtent, kMaxExtent, constrain));
            return;
        }
        float dx = (x - press_x) / L.scale(), dy = -(y - press_y) / L.scale();
        if (drag == Drag::Speaker) {
            if (drag_index < 0 || drag_index >= static_cast<int>(spk.size()) || (dx == 0.0f && dy == 0.0f)) return;
            Point& s = spk[static_cast<size_t>(drag_index)];
            const float nx = std::clamp(drag_start.x + dx, -extent, extent), ny = std::clamp(drag_start.y + dy, -extent, extent);
            if (constrain) {     // Shift: only the azimuth changes
                fromPolar(azimuthOf(nx, ny), std::hypot(drag_start.x, drag_start.y), s.x, s.y);
            } else {
                s.x = nx;
                s.y = ny;
            }
            if (static_cast<size_t>(drag_index) < spk_el.size()) spk_el[static_cast<size_t>(drag_index)] = 0.0f;
            elevated_warned = false;
            speakersChanged(true);
            return;
        }
        if (drag_index < 0 || drag_index >= count()) return;
        Point p = src[static_cast<size_t>(drag_index)];
        const float up = ((x - press_x) - (y - press_y)) * (constrain ? 0.2f : 1.0f);   // fields: up and right increase
        switch (drag) {
            case Drag::Source: {
                if (dx == 0.0f && dy == 0.0f) { p.x = drag_start.x; p.y = drag_start.y; break; }
                const float lim_x = std::max(extent, std::abs(drag_start.x)), lim_y = std::max(extent, std::abs(drag_start.y));
                float nx = std::clamp(drag_start.x + dx, -lim_x, lim_x), ny = std::clamp(drag_start.y + dy, -lim_y, lim_y);
                if (constrain) {
                    if (polar_view) fromPolar(azimuthOf(nx, ny), std::hypot(drag_start.x, drag_start.y), nx, ny);
                    else if (std::abs(dx) >= std::abs(dy)) ny = drag_start.y;
                    else nx = drag_start.x;
                }
                p.x = nx;
                p.y = ny;
                break;
            }
            case Drag::Radius:
                p.r = std::min(2.0f * extent, std::hypot(L.wx(x) - p.x, L.wy(y) - p.y));
                break;
            case Drag::FieldA:
            case Drag::FieldB: {
                float a, b;
                coordsOf(drag_start, polar_view, a, b);
                if (drag == Drag::FieldA) a = polar_view ? wrap180(a + std::round(up)) : a + up * 0.01f;
                else b = polar_view ? std::max(0.0f, b + up * 0.01f) : b + up * 0.01f;
                setCoords(p, polar_view, a, b);
                break;
            }
            case Drag::FieldR: p.r = std::max(0.0f, drag_start.r + up * 0.01f); break;
            default: return;
        }
        modify(drag_index, p, true);
    }

    void mouseReleased(float, float, int) {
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
        plane::Hit h;
        const bool on_zoom = plane::ZoomSlider::inside(L, x, y);
        if (on_zoom != zoom.hover) {
            zoom.hover = on_zoom;
            redraw();
        }
        if (inPlane(L, y) && !on_zoom) {
            if (edit_speakers) {
                h.index = hitSpeaker(L, x, y);
                if (h.index >= 0) h.part = plane::Part::Body;
            } else {
                h = hitActive(L, x, y);
            }
        }
        if (h.index != hover.index || h.part != hover.part) {
            hover = h;
            redraw();
        }
    }

    void onResized(int, int h) {
        if (st.expanded && h >= 80) st.expandedH = h;
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const plane::Layout L = lay();
        plane::drawFrame(g, W, H, st, !isPlugDataBackend());
        if (!st.expanded) {
            if (L.headerH > 0.0f) {
                std::string title = st.label;
                title += " [" + std::to_string(activeCount()) + " src, " + std::to_string(spk.size()) + " spk]";
                plane::drawHeader(*this, g, L, st, W, title, polar_view ? "polar" : "cart");
            }
            return;
        }

        const bool rings = show_rings && extent >= 2.0f;
        float step = extent > 6.0f ? std::ceil(extent / 4.0f) : (extent > 2.0f ? 1.0f : 0.5f);
        if (polar_view && rings) step = static_cast<float>(plane::ringStep(extent));    // the grid circles are the rings
        if (polar_view) {
            plane::gridPolar(g, L, st, step, 30);
            if (L.side >= 140.0f) {
                const float half = L.side * 0.5f;
                auto tag = [&](const char* s, float x, float y) {
                    g.setColor(st.text.withAlpha(0.7f));
                    drawTextCY(g, s, x - textWidth(s, 7.0f) * 0.5f, y, textWidth(s, 7.0f) + 4.0f, 7.0f);
                };
                tag("0", L.sx(0.0f) + 8.0f, L.py + 6.0f);
                tag("180", L.sx(0.0f) + 12.0f, L.py + 2.0f * half - 6.0f);
                tag("90", L.px + 8.0f, L.sy(0.0f) - 6.0f);
                tag("-90", L.px + L.side - 10.0f, L.sy(0.0f) - 6.0f);
            }
        } else {
            plane::gridCartesian(g, L, st, step);
        }
        if (!polar_view || std::abs(std::fmod(1.0f, step)) > 1e-3f) {     // the reference circle, rho = 1
            const float r = L.scale();
            g.setColor(st.text.withAlpha(0.3f));
            g.strokeEllipse(L.sx(0.0f) - r, L.sy(0.0f) - r, 2.0f * r, 2.0f * r, 1.0f);
        }
        if (rings) drawDistanceRings(g, L);
        // the listener, facing front (smaller when the reference circle gets tiny)
        {
            const float cx = L.sx(0.0f), cy = L.sy(0.0f), k = std::clamp(L.scale() / 24.0f, 0.5f, 1.0f);
            g.setColor(st.text.withAlpha(0.6f));
            g.strokeEllipse(cx - 4.0f * k, cy - 4.0f * k, 8.0f * k, 8.0f * k, 1.0f);
            g.drawLine(cx - 2.5f * k, cy - 4.0f * k, cx, cy - 8.0f * k, 1.0f);
            g.drawLine(cx, cy - 8.0f * k, cx + 2.5f * k, cy - 4.0f * k, 1.0f);
        }

        for (int i = 0; i < count(); ++i) {
            if (!isActive(i)) continue;
            const bool sel = i == selected;
            plane::drawZone(g, L, st, src[static_cast<size_t>(i)], st.of(i), sel,
                            !edit_speakers && hover.part == plane::Part::Edge && hover.index == i, sel ? 0.25f : 0.0f);
        }
        if (show_trail) {
            for (size_t i = 0; i < trails.size() && i < src.size(); ++i) {
                if (!isActive(static_cast<int>(i))) continue;
                const auto& t = trails[i];
                for (size_t k = 0; k < t.size(); ++k) {
                    const float a = static_cast<float>(k + 1) / static_cast<float>(t.size() + 1);
                    g.setColor(Color::lerp(st.bg, st.of(static_cast<int>(i)), 0.15f + 0.65f * a));
                    g.fillEllipse(L.sx(t[k].first) - 1.5f, L.sy(t[k].second) - 1.5f, 3.0f, 3.0f);
                }
            }
        }
        if (show_particles && !scene_particles_.empty()) {
            for (const auto& kv : scene_particles_) {
                for (const auto& pt : kv.second) {
                    const auto w = gramsci::spk::toWorld(pt.az, pt.el, pt.r);
                    const float rad = 2.0f + 1.5f * pt.alpha;
                    const Color pcol = (pt.src >= 0) ? st.of(pt.src) : st.hl;
                    g.setColor(pcol.withAlpha(0.18f + 0.65f * pt.alpha));
                    g.fillEllipse(L.sx(w.x) - rad, L.sy(w.y) - rad, 2.0f * rad, 2.0f * rad);
                }
            }
        }

        // speakers: the fill shows the gain of the selected source
        if (show_spk || edit_speakers) {
            const std::vector<float> gs = isActive(selected) ? gains(src[static_cast<size_t>(selected)])
                                                             : std::vector<float>(spk.size(), 0.0f);
            const float r = std::clamp(L.scale() * 0.2f, 3.0f, 7.0f);      // zoomed far out, the speakers shrink
            for (size_t i = 0; i < spk.size(); ++i) {
                const float x = L.sx(spk[i].x), y = L.sy(spk[i].y), level = std::clamp(gs[i], 0.0f, 1.0f);
                g.setColor(Color::lerp(st.bg, st.of(selected), level));
                g.fillRoundedRect(x - r, y - r, 2.0f * r, 2.0f * r, 2.0f);
                const bool over = edit_speakers && hover.index == static_cast<int>(i);
                g.setColor(over || edit_speakers ? st.hl : st.text.withAlpha(0.8f));
                g.strokeRoundedRect(x - r, y - r, 2.0f * r, 2.0f * r, 2.0f, over ? 2.0f : 1.0f);
                const std::string n = std::to_string(i);
                g.setColor(level > 0.6f ? st.onPoint : st.text);
                if (r >= 5.5f) drawTextCY(g, n, x - textWidth(n, 7.0f) * 0.5f, y, textWidth(n, 7.0f) + 4.0f, 7.0f);
                if (show_levels && L.side >= 180.0f && L.scale() >= 45.0f && spk.size() <= 16) {
                    char s[16] = "-inf";
                    if (level > 0.001f) std::snprintf(s, sizeof s, "%.0f", 20.0 * std::log10(static_cast<double>(level)));
                    const float tw = textWidth(s, 7.0f);
                    const float ty = y > L.py + L.side * 0.85f ? y - r - 6.0f : y + r + 6.0f;
                    g.setColor(st.text.withAlpha(0.7f));
                    drawTextCY(g, s, x - tw * 0.5f, ty, tw + 4.0f, 7.0f);
                }
            }
        }

        // handles, the selected one on top
        for (int k = 0; k < count(); ++k) {
            const int i = (selected + 1 + k) % count();
            if (!isActive(i)) continue;
            plane::drawHandle(*this, g, L, st, src[static_cast<size_t>(i)], i, st.of(i), i == selected && !edit_speakers,
                              !edit_speakers && hover.part == plane::Part::Body && hover.index == i);
        }

        if (L.headerH > 0.0f) {
            std::string title = st.label;
            title += " [" + std::to_string(activeCount()) + " src, " + std::to_string(spk.size()) + " spk]";
            if (edit_speakers) title += " editing speakers";
            plane::drawHeader(*this, g, L, st, W, title, polar_view ? "polar" : "cart");
        }
        zoom.draw(*this, g, L, st, extent, kMinExtent, kMaxExtent);
        if (L.barH > 0.0f) drawBarItems(g, L);
    }

    // numbered circles of radius 2, 3...: how far outside the reference circle the sources are
    void drawDistanceRings(gramsci::Graphics& g, const plane::Layout& L) {
        const float cx = L.sx(0.0f), cy = L.sy(0.0f);
        for (int k : plane::distanceRings(extent)) {
            const float r = static_cast<float>(k) * L.scale();
            g.setColor(st.grid.withAlpha(0.75f));
            g.strokeEllipse(cx - r, cy - r, 2.0f * r, 2.0f * r, 0.9f);
            const float d = static_cast<float>(k) * 0.70710678f;                // front right
            const std::string n = std::to_string(k);
            g.setColor(st.text.withAlpha(0.65f));
            drawTextCY(g, n, L.sx(d) + 2.0f, L.sy(d) - 5.0f, textWidth(n, 7.0f) + 4.0f, 7.0f);
        }
    }

    void drawBarItems(gramsci::Graphics& g, const plane::Layout& L) {
        plane::drawBar(g, L, st, static_cast<float>(width()));
        const Color ink = st.barInk;
        const Point& p = src[static_cast<size_t>(selected)];
        float a, b;
        coordsOf(p, polar_view, a, b);
        char s[32];
        for (const auto& slot : barSlots()) {
            switch (slot.id) {
                case BandPrev: plane::barIcon(g, L, slot, "chevron-left", 11.0f, ink.withAlpha(0.85f)); break;
                case BandNext: plane::barIcon(g, L, slot, "chevron-right", 11.0f, ink.withAlpha(0.85f)); break;
                case Readout:
                    plane::barText(*this, g, L, slot, std::to_string(selected) + "/" + std::to_string(activeCount()), ink);
                    break;
                case FieldA:
                    if (polar_view) std::snprintf(s, sizeof s, "az %.0f", static_cast<double>(std::round(a) + 0.0f));
                    else std::snprintf(s, sizeof s, "x %.2f", static_cast<double>(a));
                    plane::barText(*this, g, L, slot, s, ink);
                    break;
                case FieldB:
                    std::snprintf(s, sizeof s, polar_view ? "d %.2f" : "y %.2f", static_cast<double>(b));
                    plane::barText(*this, g, L, slot, s, ink);
                    break;
                case FieldR:
                    std::snprintf(s, sizeof s, "r %.2f", static_cast<double>(p.r));
                    plane::barText(*this, g, L, slot, s, ink);
                    break;
                case LawName: plane::barText(*this, g, L, slot, kLawNames[static_cast<int>(law)], ink); break;
                case Edit:
                    plane::barIcon(g, L, slot, "volume-2", 13.0f, edit_speakers ? st.hl : ink.withAlpha(0.85f));
                    break;
                case Add: plane::barIcon(g, L, slot, "plus", 13.0f, ink.withAlpha(count() < kMaxSources ? 0.85f : 0.3f)); break;
                case Remove: plane::barIcon(g, L, slot, "trash-2", 12.0f, ink.withAlpha(activeCount() > 1 ? 0.85f : 0.3f)); break;
                default: break;
            }
        }
    }

    // ------------------------------------------------------------------ messages
    void setLaw(Law l, bool output) {
        if (l == law) return;
        law = l;
        elevated_warned = false;
        warnElevatedIfNeeded();
        redraw();
        if (output)
            for (int i = 0; i < count(); ++i) emitGains(i);
    }

    void setOutputMode(bool view, OutputMode out, bool output) {
        const bool changed = out != out_mode;
        polar_view = view;
        out_mode = out;
        redraw();
        if (output && changed) {
            for (int i = 0; i < count(); ++i) {
                if (out_mode == OutputMode::Engine) emitActive(i);
                if (isActive(i)) {
                    emitPosition(i);
                    if (out_mode == OutputMode::Engine) {
                        t_atom a[2];
                        SETFLOAT(&a[0], static_cast<t_float>(i));
                        SETFLOAT(&a[1], src[static_cast<size_t>(i)].r);
                        outletAnything(OutPos, gensym("spread"), 2, a);
                    }
                }
            }
        }
    }

    static void onOutputClock(GrPan2d* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->scene_pending_) {
            self->scene_pending_ = false;
            self->scene_particles_.clear();
            self->scene_.setScene(self->pending_scene_, self->hdr.canvas, false);
        }
        const int upto = self->pending_clear;
        self->pending_clear = 0;
        if (upto > 0) self->emitAll(upto);
    }

    void onBang(int) {
        redraw();
        emitAll();
    }

    // source a b [spread], in the output coordinates (or i az el [rho] in engine mode)
    void onList(int, int argc, t_atom* argv) {
        if (argc >= 3) sourceMessage(argc, argv, polarOut(), true);
    }

    void sourceMessage(int argc, t_atom* argv, bool polar, bool output) {
        const int i = static_cast<int>(atom_getfloat(&argv[0]));
        if (i < 0 || i >= count()) {
            pd_error(this, "gr.spat.2d: there is no source %d", i);
            return;
        }
        Point p = src[static_cast<size_t>(i)];
        setCoords(p, polar, atom_getfloat(&argv[1]), atom_getfloat(&argv[2]));
        if (argc >= 4) p.r = atom_getfloat(&argv[3]);
        modify(i, p, output);
    }

    void posMessage(int argc, t_atom* argv, bool output) {
        if (argc < 3 || argv[0].a_type != A_FLOAT) return;
        const int i = static_cast<int>(atom_getfloat(&argv[0]));
        if (i < 0 || i >= count()) {
            pd_error(this, "gr.spat.2d: there is no source %d", i);
            return;
        }
        syncVectors();
        const float az = gramsci::spk::wrap180(atom_getfloat(&argv[1]));
        const float el = std::clamp(atom_getfloat(&argv[2]), -90.0f, 90.0f);
        const float rho = argc >= 4 && argv[3].a_type == A_FLOAT ? std::max(0.0f, atom_getfloat(&argv[3])) : 1.0f;
        float x = 0.0f, y = 0.0f, z = 0.0f;
        gramsci::spk::sphericalToWorld(az, el, rho, x, y, z);
        src_z[static_cast<size_t>(i)] = z;
        Point p = src[static_cast<size_t>(i)];
        p.x = x;
        p.y = y;
        modify(i, p, output);
    }

    // inlets 1..3: first and second coordinate (output coordinates) and spread of the selected source;
    // rightmost inlet (3) also accepts `scene <name>` for cable-based scene linking
    void onInlet(int idx, t_symbol* s, int argc, t_atom* argv) {
        if (idx == 3 && s && std::strcmp(s->s_name, "scene") == 0 && argc >= 1) {
            handle("scene", argc, argv, false);
            return;
        }
        if (idx < 1 || idx > 3 || argc < 1 || argv[0].a_type != A_FLOAT) return;
        Point p = src[static_cast<size_t>(selected)];
        const float v = atom_getfloat(&argv[0]);
        const bool pol = polarOut();
        if (idx == 3) p.r = v;
        else {
            float a, b;
            coordsOf(p, pol, a, b);
            (idx == 1 ? a : b) = v;
            // an azimuth given to a source at the center moves it to the circle
            if (pol && idx == 1 && b == 0.0f) b = 1.0f;
            setCoords(p, pol, a, b);
        }
        modify(selected, p, true);
    }

    void onFloat(int, float f) { select(static_cast<int>(f), true); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (s) handle(s->s_name, argc, argv, true);
    }

    void handle(const std::string& sel, int argc, t_atom* argv, bool output) {
        std::vector<gramsci::AtomValue> words;
        for (int i = 0; i < argc; ++i) words.push_back(gramsci::AtomValue::fromAtom(argv[i]));
        auto num = [&](int i, float d = 0.0f) {
            return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d;
        };
        auto flag = [&](bool now) { return argc == 0 ? !now : num(0, 1.0f) != 0.0f; };
        auto wordIs = [&](const char* w) { return argc >= 1 && words[0].raw == w; };

        if (sel == "set") {
            if (restoringState()) restored_keep_ = true;
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && words[0].raw != "set") handle(words[0].raw, argc - 1, argv + 1, false);
            else if (argc >= 3) sourceMessage(argc, argv, polarOut(), false);
        } else if (sel == "scene") {
            scene_particles_.clear();
            scene_.setScene(argc >= 1 ? gramsci::atomsToText(argc, argv) : "none", hdr.canvas, false);
            redraw();
        } else if (sel == "source" && argc >= 3) {
            sourceMessage(argc, argv, polarOut(), output);
        } else if (sel == "pos" && argc >= 3) {
            posMessage(argc, argv, output);
        } else if (sel == "xy" && argc >= 3) {
            sourceMessage(argc, argv, false, output);
        } else if (sel == "polar" && argc >= 3) {
            sourceMessage(argc, argv, true, output);
        } else if (sel == "active" && argc >= 2) {
            syncVectors();
            const bool on = num(1, 1.0f) != 0.0f;
            if (wordIs("all")) {
                for (int i = 0; i < count(); ++i) {
                    if (src_active[static_cast<size_t>(i)] == on) continue;
                    src_active[static_cast<size_t>(i)] = on;
                    if (output) {
                        emitActive(i);
                        emitGains(i);
                        if (on) emitPosition(i);
                    }
                }
                redraw();
                if (output) {
                    scene_.publishSources(toSrcList());
                    emitCount();
                }
            } else {
                const int i = static_cast<int>(num(0, -1.0f));
                if (i < 0 || i >= count()) {
                    pd_error(this, "gr.spat.2d: there is no source %d", i);
                    return;
                }
                if (src_active[static_cast<size_t>(i)] != on) {
                    src_active[static_cast<size_t>(i)] = on;
                    if (!on && selected == i) {
                        const int nxt = firstActive();
                        if (nxt >= 0) selected = nxt;
                    } else if (on && !isActive(selected)) {
                        selected = i;
                    }
                    redraw();
                    if (output) {
                        scene_.publishSourceActive(i, on);
                        emitCount();
                        emitActive(i);
                        emitGains(i);
                        if (on) emitPosition(i);
                    }
                }
            }
        } else if (sel == "route") {
            spk_route.clear();
            if (!wordIs("auto")) {
                for (int i = 0; i < argc; ++i)
                    if (argv[i].a_type == A_FLOAT) spk_route.push_back(std::max(0, static_cast<int>(num(i))));
            }
        } else if (sel == "heights") {
            syncVectors();
            for (int i = 0; i < argc && i < count(); ++i)
                if (argv[i].a_type == A_FLOAT) src_z[static_cast<size_t>(i)] = atom_getfloat(&argv[i]);
        } else if (sel == "elevated") {
            spk_el.assign(spk.size(), 0.0f);
            for (int i = 0; i < argc && i < static_cast<int>(spk.size()); ++i)
                if (argv[i].a_type == A_FLOAT) spk_el[static_cast<size_t>(i)] = atom_getfloat(&argv[i]);
            elevated_warned = false;
            warnElevatedIfNeeded();
        } else if ((sel == "spread" || sel == "radius") && argc >= 2) {
            const int i = static_cast<int>(num(0, -1.0f));
            if (i < 0 || i >= count()) return;
            Point p = src[static_cast<size_t>(i)];
            p.r = num(1);
            modify(i, p, output);
        } else if (sel == "name" && argc >= 1) {
            const int i = static_cast<int>(num(0, -1.0f));
            if (i < 0 || i >= count()) return;
            Point p = src[static_cast<size_t>(i)];
            p.name = gramsci::atomsToText(argc - 1, argv + 1);
            modify(i, p, output);
        } else if (sel == "add") {
            Point p;
            if (argc >= 2) setCoords(p, polarOut(), num(0), num(1));
            p.r = std::max(0.0f, num(2));
            addSource(p, output);
        } else if (sel == "remove") {
            removeSource(argc >= 1 ? static_cast<int>(num(0)) : selected, output);
        } else if (sel == "sources" && argc >= 1) {
            if (argc == 1) setCount(static_cast<int>(num(0, 1.0f)), output);
            else {
                const int old = count();
                if (parseSources(words, src)) listChanged(old, output);
            }
        } else if (sel == "sources3d" && argc >= 4) {
            const int old = count();
            if (parseSources3D(words)) listChanged(old, output);
        } else if (sel == "reset") {
            const int old = count();
            src = initial_src;
            src_active.assign(src.size(), true);
            src_z.assign(src.size(), 0.0f);
            if (!(scene_.joined() && scene_.hasEditor())) {
                spk = initial_spk;
                spk_el.assign(spk.size(), 0.0f);
                elevated_warned = false;
                if (output) speakersChanged(false);
            }
            listChanged(old, output);
        } else if (sel == "select" && argc >= 1) {
            select(static_cast<int>(num(0, 0.0f)), output);
        } else if (sel == "speakers" || (sel == "layout" && argc >= 1)) {
            if (rejectSpkIfEditor()) return;
            if (parseSpeakers(words, spk)) speakersChanged(output);
        } else if (sel == "speakers3d") {
            if (rejectSpkIfEditor()) return;
            if (parseSpeakers3D(words, spk)) speakersChanged(output);
        } else if (sel == "imaginary") {
            return;       // sent by gr.spat.speakers; a plane has no use for imaginary speakers
        } else if (sel == "speakerpos") {
            if (rejectSpkIfEditor()) return;
            if (parseSpeakerPos(words, spk)) speakersChanged(output);
        } else if (sel == "speaker" && argc >= 2) {
            if (rejectSpkIfEditor()) return;
            const int i = static_cast<int>(num(0, -1.0f));
            if (i < 0 || i >= static_cast<int>(spk.size())) {
                pd_error(this, "gr.spat.2d: there is no speaker %d", i);
                return;
            }
            Point& p = spk[static_cast<size_t>(i)];
            float az = num(1), dist = std::hypot(p.x, p.y);
            float el = 0.0f;
            if (argc >= 4) {
                el = std::clamp(num(2), -90.0f, 90.0f);
                dist = std::max(0.0f, num(3)) * std::cos(el * kPi / 180.0f);
            } else if (argc >= 3) {
                dist = std::max(0.0f, num(2));
            }
            fromPolar(az, dist, p.x, p.y);
            spk_el.resize(spk.size(), 0.0f);
            spk_el[static_cast<size_t>(i)] = el;
            elevated_warned = false;
            speakersChanged(output);
        } else if (sel == "law" && argc >= 1) {
            setLaw(static_cast<Law>(gramsci::choiceIndex(argc, argv, {"dbap", "vbap", "pair"}, static_cast<int>(law))), output);
        } else if ((sel == "rolloff" || sel == "blur" || sel == "att") && argc >= 1) {
            if (sel == "rolloff") rolloff = std::clamp(num(0), 0.0f, 48.0f);
            else if (sel == "blur") blur = std::clamp(num(0), 0.0f, 4.0f);
            else att = std::clamp(num(0), 0.0f, 48.0f);
            redraw();
            if (output)
                for (int i = 0; i < count(); ++i) emitGains(i);
        } else if (sel == "coords" || sel == "mode") {
            const bool p = argc == 0 ? !polar_view : wordIs("polar") || num(0) != 0.0f;
            setOutputMode(p, p ? OutputMode::Polar : OutputMode::Cart, output);
        } else if (sel == "view") {
            setOutputMode(argc == 0 ? !polar_view : wordIs("polar") || num(0) != 0.0f, out_mode, output);
        } else if (sel == "output") {
            OutputMode next = out_mode;
            if (argc == 0) next = static_cast<OutputMode>((static_cast<int>(out_mode) + 1) % 3);
            else if (wordIs("engine")) next = OutputMode::Engine;
            else if (wordIs("polar") || (argv[0].a_type == A_FLOAT && num(0) == 1.0f)) next = OutputMode::Polar;
            else if (wordIs("cart") || (argv[0].a_type == A_FLOAT && num(0) == 0.0f)) next = OutputMode::Cart;
            else if (argv[0].a_type == A_FLOAT && num(0) == 2.0f) next = OutputMode::Engine;
            setOutputMode(polar_view, next, output);
        } else if (sel == "extent" && argc >= 1) {
            extent = std::clamp(num(0, 1.25f), kMinExtent, kMaxExtent);
            redraw();
        } else if (sel == "zoomslider") {
            zoom_slider = flag(zoom_slider);
            zoom.hover = false;
            redraw();
        } else if (sel == "rings") {
            show_rings = flag(show_rings);
            redraw();
        } else if (sel == "editspeakers") {
            edit_speakers = flag(edit_speakers);
            hover = {};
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
        } else if (sel == "levels") {
            show_levels = flag(show_levels);
            redraw();
        } else if (sel == "particles") {
            show_particles = flag(show_particles);
            redraw();
        } else if (sel == "showspk") {
            show_spk = flag(show_spk);
            redraw();
        } else if (sel == "dump") {
            std::vector<t_atom> a(spk.size() * 2);
            for (size_t i = 0; i < spk.size(); ++i) {
                SETFLOAT(&a[i * 2], azimuthOf(spk[i].x, spk[i].y));
                SETFLOAT(&a[i * 2 + 1], std::hypot(spk[i].x, spk[i].y));
            }
            outletAnything(OutInfo, gensym("speakerpos"), static_cast<int>(a.size()), a.data());
            std::vector<t_atom> b(src.size() * 3);
            for (size_t i = 0; i < src.size(); ++i) {
                SETFLOAT(&b[i * 3], src[i].x);
                SETFLOAT(&b[i * 3 + 1], src[i].y);
                SETFLOAT(&b[i * 3 + 2], src[i].r);
            }
            outletAnything(OutInfo, gensym("sources"), static_cast<int>(b.size()), b.data());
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
            pd_error(this, "gr.spat.2d: no method for '%s'", sel.c_str());
        }
    }

    // ------------------------------------------------------------------ properties
    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        if (!scene_.hasEditor()) {
            Atoms speakers;
            speakers.s("speakerpos");
            for (const auto& p : spk) speakers.f(azimuthOf(p.x, p.y)).f(std::hypot(p.x, p.y));
            w.msg("set", speakers);
            bool anyEl = false;
            for (size_t i = 0; i < spk.size(); ++i)
                if (std::abs(elOfSpk(i)) > 1e-4f) { anyEl = true; break; }
            if (anyEl) {
                Atoms el;
                el.s("elevated");
                for (size_t i = 0; i < spk.size(); ++i) el.f(elOfSpk(i));
                w.msg("set", el);
            }
            if (!spk_route.empty()) {
                Atoms rt;
                rt.s("route");
                for (int c : spk_route) rt.f(static_cast<float>(c));
                w.msg("set", rt);
            }
        }
        Atoms sources;
        sources.s("sources");
        for (const auto& p : src) sources.f(p.x).f(p.y).f(p.r);
        w.msg("set", sources);
        bool anyZ = false;
        for (size_t i = 0; i < src.size(); ++i)
            if (std::abs(zOf(static_cast<int>(i))) > 1e-4f) { anyZ = true; break; }
        if (anyZ) {
            Atoms zs;
            zs.s("heights");
            for (size_t i = 0; i < src.size(); ++i) zs.f(zOf(static_cast<int>(i)));
            w.msg("set", zs);
        }
        for (size_t i = 0; i < src.size(); ++i) {
            if (!isActive(static_cast<int>(i))) w.msg("set", Atoms().s("active").f(static_cast<float>(i)).f(0.0f));
            Atoms n;
            n.s("name").f(static_cast<float>(i)).words(src[i].name);
            w.msg("set", n);
        }
        w.msg("set", Atoms().s("select").f(static_cast<float>(selected)));
    }
    int sources_before_recall = 0;
    void presetBegin() { sources_before_recall = count(); }
    void presetOutput() { listChanged(sources_before_recall, true); }    // selection, gains and positions
    bool savesProperty(const std::string& m) const {
        return m != "set_srcpos" && m != "set_speakers" && m != "set_count" && m != "set_select";
    }

    std::string propertyArgName(const std::string& m) const {
        if (m == "set_count") return "sources";
        if (m == "set_srcpos" || m == "set_select") return "";
        return m.rfind("set_", 0) == 0 ? m.substr(4) : m;
    }

    void declareProperties(PropertyBuilder& b) {
        if (!b.state) {
            declared_src = sourceText();
            declared_spk = speakerText();
        }
        const std::string sc = scene_pending_ ? pending_scene_ : (scene_.scene_name.empty() ? "none" : scene_.scene_name);
        b.section("Sources");
        b.addText("Sources (x y spread)", "set_srcpos", declared_src.c_str());
        b.addInt("Number of sources", "set_count", count(), 1, kMaxSources);
        b.addInt("Selected source", "set_select", selected, 0, kMaxSources - 1);

        b.section("Panning");
        b.addText("Speakers (layout or azimuths)", "set_speakers", declared_spk.c_str());
        b.addText("Scene (name or none)", "set_scene", sc.c_str());
        b.addCombo("Law", "set_law", static_cast<int>(law), {"dbap", "vbap", "pair"});
        b.addFloat("DBAP rolloff (dB)", "set_rolloff", rolloff, 0.0f, 48.0f);
        b.addFloat("DBAP blur", "set_blur", blur, 0.0f, 4.0f);
        b.addFloat("Distance attenuation (dB)", "set_att", att, 0.0f, 48.0f);

        b.section("View");
        b.addText("Label", "set_label", st.label.c_str());
        b.addCombo("Display", "set_view", polar_view ? 1 : 0, {"cart", "polar"});
        b.addCombo("Output", "set_output", static_cast<int>(out_mode), {"cart", "polar", "engine"});
        b.addFloat("Extent", "set_extent", extent, kMinExtent, kMaxExtent);
        b.addBool("Zoom slider", "set_zoomslider", zoom_slider);
        b.addBool("Distance rings", "set_rings", show_rings);
        b.addBool("Edit speakers", "set_editspeakers", edit_speakers);
        b.addBool("Show loudspeakers", "set_showspk", show_spk);
        b.addBool("Speaker levels", "set_levels", show_levels);
        b.addBool("Scene particles", "set_particles", show_particles);
        b.addBool("Trails", "set_trail", show_trail);
        b.addInt("Trail length (points)", "set_traillen", trail_len, 2, kMaxTrail);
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
        if (m == "label") { st.label = gramsci::atomsToText(argc, argv); return; }
        if (argc < 1) return;
        const int old = count();
        bool changed = false;
        if (m == "srcpos" || m == "speakers") {
            const std::string text = gramsci::atomsToText(argc, argv);
            if (text == (m == "srcpos" ? declared_src : declared_spk)) return;   // an untouched field
            handle(m == "srcpos" ? "sources" : "speakers", argc, argv, false);
            (m == "srcpos" ? declared_src : declared_spk) = text;
            changed = true;
        } else if (m == "count") {
            setCount(static_cast<int>(atom_getfloat(&argv[0])), false);
            changed = count() != old;
        } else if (m == "view") {
            polar_view = atom_getfloat(&argv[0]) != 0.0f;
        } else if (m == "output") {
            const OutputMode next = static_cast<OutputMode>(
                gramsci::choiceIndex(argc, argv, {"cart", "polar", "engine"}, static_cast<int>(out_mode)));
            changed = next != out_mode;
            out_mode = next;
        } else if (m == "select") {
            select(static_cast<int>(atom_getfloat(&argv[0])), false);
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
            handle(m, argc, argv, false);
            changed = m == "law" || m == "rolloff" || m == "blur" || m == "att";
        }
        if (changed) {
            pending_clear = std::max(pending_clear, old);
            clock_delay(output_clock, 0.0);
        }
    }

    static void loadbangMethod(GrPan2d* self, t_floatarg action) {
        if (static_cast<int>(action) != 0) return;   // LB_LOAD
        gramsci::StateLock lk(self->stateMutex());
        self->onBang(0);
    }
};

extern "C" void setup_gr0x2espat0x2e2d(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPan2d::registerClass("gr.spat.2d");
    GrPan2d::registerAlias("gr.pan2d_ctl");
    class_addmethod(GrPan2d::pdClass(), reinterpret_cast<t_method>(&GrPan2d::loadbangMethod),
                    gensym("loadbang"), A_DEFFLOAT, 0);
}

extern "C" void setup_gr0x2epan2d_ctl(void) {
    setup_gr0x2espat0x2e2d();
}
