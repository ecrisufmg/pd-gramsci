/**
 * @file spat_phys.cpp
 * @brief gr.spat.phys: bodies moving and colliding inside a sphere or a box, for spatial control (control only)
 *
 * The simulation (src/core/gr_physsim.h) runs on Pd's clock, one step ahead: at each tick the object sends the state
 * the previous step reached, then computes the next step and schedules every impact at the exact logical time it
 * happened inside that step. Positions and impacts therefore agree, one step late.
 *
 * Outlet 0: positions for [gr.amb.enc~] / [gr.spat.3d] (`pos <i> <az> <el> <rho>`, or `xyz` with `@output xyz`).
 *   With `@voices V` (V > 0) it carries instead the position of each impact for the voice that plays it.
 * Outlet 1: impacts. `hit <i> <j> <vel> <az> <el> <rho> <mass>` and `wall <i> <face> <vel> <az> <el> <rho> <mass>`,
 *   or `voice <k> <vel> hit <i> <j>` / `voice <k> <vel> wall <i> <face>` with `@voices`.
 * Outlet 2: information (`count`, `select`, `energy`, `body` lines from `dump`; with `@facing 1`, `facing <i> <deg>
 *   <speed>` with every position: 0 when the body moves towards the listener, 180 when it moves away; `field
 *   <active> <total>` after each `field` message).
 *
 * Flow field: `field <stride> <offset> <values...>` reads blocks of `stride` numbers with `x y vx vy` from `offset`
 * (a list of tracked points seen by a camera, y up). Each point is mapped onto the horizontal plane around `origin`
 * (the room centre and the listener): (x - ox, y - oy) times `fieldscale`, mirrored with `fieldflip`, turned
 * `fieldrotate` degrees counter-clockwise; its velocity turns the same way. Only the part of the speed above
 * `fieldthresh` pushes, with `fieldgain`, over a gaussian of width `fieldradius`. Without a new list for `fieldhold`
 * seconds the field fades out. `@planar 1` keeps the bodies on the plane z = 0.
 */

#include "gramsci.hpp"
#include "gr_physsim.h"
#include "gr_sphere.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace plane = gramsci::plane;
namespace sphere = gramsci::sphere;
namespace ps = gramsci::physsim;

constexpr int kMaxVoices = 1024;
constexpr int kMaxTrail = 1000;
constexpr float kMinExtent = 0.25f, kMaxExtent = sphere::kMaxRadius;
const char* const kShapeNames[3] = {"none", "sphere", "box"};
const char* const kViews[4] = {"3d", "top", "front", "side"};

enum class OutputMode { Polar = 0, Xyz = 1 };

struct Pending {
    double at = 0.0;        // Pd system time
    ps::Event e;
};

}  // namespace

class GrSpatPhys : public gramsci::Object<GrSpatPhys> {
public:
    using Color = gramsci::Color;
    using Graphics = gramsci::Graphics;

    enum OutletIdx { OutPos = 0, OutEvents = 1, OutInfo = 2 };
    enum class Drag { None, Orbit, Body };

    ps::World world;
    ps::World initial;                       // what `reset` returns to
    bool running = false;
    float rate = 60.0f;                      // simulation steps per second
    float outrate = 60.0f;                   // position messages per second
    int substeps = 4;
    float velscale = 1.0f;
    bool facing_out = false;                 // facing <i> <deg> <speed> on outlet 2 with the positions
    int voices = 0;                          // 0: one channel per body; > 0: one channel per impact voice
    int next_voice = 0;
    OutputMode out_mode = OutputMode::Polar;
    double def_mass = 1.0, def_radius = 0.05;
    unsigned seed = 1;
    std::mt19937 rng{1};

    std::vector<ps::Vec3> last_out;          // last position sent per body
    std::vector<char> last_active;

    // flow field: the points as they arrive (x y vx vy) and how they are mapped onto the room
    struct RawSource {
        float x, y, vx, vy;
    };
    std::vector<RawSource> field_raw;
    std::vector<char> field_on;              // above the threshold, per point (for the view)
    float origin_x = 0.5f, origin_y = 0.5f;
    float field_scale = 4.0f, field_rotate = 0.0f, field_thresh = 0.1f, field_hold = 0.25f;
    bool field_flip = false;
    double field_time = 0.0;                 // Pd system time of the last list
    double out_acc = 0.0;
    std::deque<Pending> queue;               // impacts waiting for their logical time
    t_clock* tick_clock = nullptr;
    t_clock* event_clock = nullptr;

    // view
    sphere::Camera cam;
    plane::Style st;
    float extent = 1.25f;
    bool extent_auto = true;
    bool show_trail = false;
    int trail_len = 60;
    bool show_labels = true;
    bool show_head = true;
    float fps = 30.0f;
    int selected = 0;
    std::vector<float> flash;                // 1 at an impact, fades out
    std::vector<std::deque<sphere::TrailPt>> trails;
    Drag drag = Drag::None;
    float press_x = 0.0f, press_y = 0.0f, cam_yaw0 = 0.0f, cam_pitch0 = 0.0f;
    plane::ClickTimer clicks;
    float chip_x0 = 0.0f, chip_x1 = 0.0f;    // the "n run" chip in the header: a click starts or stops
    // a body held by the mouse: it does not fall, hits the others at the speed of the hand and is thrown on release
    int held = -1;
    bool held_was_fixed = false;
    bool depth_drag = false;
    ps::Vec3 held_p0;
    struct Sample {
        double t;
        ps::Vec3 p;
    };
    std::deque<Sample> held_track;

    ~GrSpatPhys() {
        if (tick_clock) clock_free(tick_clock);
        if (event_clock) clock_free(event_clock);
    }

    void onTheme(const gramsci::theme::Theme& t) { st.theme(t); }
    void redraw() { repaint(gramsci::LAYER_MAIN); }

    // ------------------------------------------------------------------ setup
    // [gr.spat.phys <bodies>] and attributes
    void setup(const gramsci::ArgParser& p) {
        ps::Params& q = world.prm;
        const auto sh = p.getValues("shape");
        if (!sh.empty()) setShape(sh);
        q.G = p.getFloat("G mutual", 0.0f);
        q.softening = std::max(0.0f, p.getFloat("softening", 0.05f));
        const auto gv = p.getFloatList("gravity");
        if (gv.size() >= 3) q.gravity = {gv[0], gv[1], gv[2]};
        else if (gv.size() == 1) q.gravity = {0.0, 0.0, gv[0]};
        q.spring = p.getFloat("spring", 0.0f);
        q.drag = std::max(0.0f, p.getFloat("drag", 0.0f));
        q.restitution = std::clamp(p.getFloat("restitution", 0.9f), 0.0f, 1.0f);
        q.wall_restitution = std::clamp(p.getFloat("wallrest", 0.9f), 0.0f, 1.0f);
        q.wall_friction = std::clamp(p.getFloat("friction", 0.0f), 0.0f, 1.0f);
        q.collide = p.getBool("collide", true);
        q.min_vel = std::max(0.0f, p.getFloat("minvel", 0.02f));
        q.planar = p.getBool("planar", false);
        q.field_gain = p.getFloat("fieldgain", 1.0f);
        q.field_radius = std::max(0.0f, p.getFloat("fieldradius", 0.5f));
        field_scale = p.getFloat("fieldscale", 4.0f);
        field_rotate = p.getFloat("fieldrotate", 0.0f);
        field_thresh = std::max(0.0f, p.getFloat("fieldthresh", 0.1f));
        field_hold = std::max(0.0f, p.getFloat("fieldhold", 0.25f));
        field_flip = p.getBool("fieldflip", false);
        const auto org = p.getFloatList("origin");
        if (org.size() >= 2) {
            origin_x = org[0];
            origin_y = org[1];
        }
        rate = std::clamp(p.getFloat("rate", 60.0f), 1.0f, 1000.0f);
        outrate = std::clamp(p.getFloat("outrate", rate), 1.0f, 1000.0f);
        substeps = std::clamp(static_cast<int>(p.getFloat("substeps", 4.0f)), 1, 64);
        velscale = p.getFloat("velscale", 1.0f);
        facing_out = p.getBool("facing", false);
        voices = std::clamp(static_cast<int>(p.getFloat("voices", 0.0f)), 0, kMaxVoices);
        out_mode = p.getString("output", "polar") == "xyz" ? OutputMode::Xyz : OutputMode::Polar;
        def_mass = std::max(1e-6f, p.getFloat("mass", 1.0f));
        def_radius = std::max(0.0f, p.getFloat("radius", 0.05f));
        seed = static_cast<unsigned>(p.getFloat("seed", 1.0f));
        rng.seed(seed);

        const int n = std::clamp(static_cast<int>(p.getFloat("bodies count", p.getPositionalFloat(0, 3.0f))), 0,
                                 ps::kMaxBodies);
        setCount(n);
        if (p.has("figure8")) {
            const auto f = p.getFloatList("figure8");
            world.figureEight(f.empty() ? 0.5 : f[0]);
            for (auto& b : world.bodies) b.r = def_radius;
        } else if (p.has("random")) {
            const auto f = p.getFloatList("random");
            randomize(f.empty() ? 0.5 : f[0]);
        }
        world.confine();
        initial = world;

        if (p.has("extent")) {
            extent = std::clamp(p.getFloat("extent", extent), kMinExtent, kMaxExtent);
            extent_auto = false;
        } else {
            autoExtent();
        }
        show_trail = p.getBool("trail", false);
        trail_len = std::clamp(static_cast<int>(p.getFloat("traillen", 60.0f)), 2, kMaxTrail);
        show_labels = p.getBool("labels", true);
        show_head = p.getBool("head", true);
        fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);
        const std::string view = p.getString("view", "3d");
        for (int i = 0; i < 4; ++i)
            if (view == kViews[i]) cam.setPreset(static_cast<sphere::ViewPreset>(i));

        const float size = p.getFloat("size", 0.0f);
        const float w = p.getFloat("width w", size > 0.0f ? size : 300.0f);
        setSize(w, p.getFloat("height h", size > 0.0f ? size : w + 20.0f));
        st.expandedH = std::max(height(), 140);
        if (!st.expanded) setSize(width(), static_cast<int>(plane::kHeaderH));
        setResizable(true, 120, static_cast<int>(plane::kHeaderH), false);
        st.palette(p.getBool("dark", true) && !p.getBool("light", false));
        st.label = "gr.spat.phys";
        st.flagsFrom(p);
        st.showBar = false;
        useTheme(p);
        if (st.colorsFrom(p)) markManualColors();

        tick_clock = clock_new(this, reinterpret_cast<t_method>(&GrSpatPhys::onTickClock));
        event_clock = clock_new(this, reinterpret_cast<t_method>(&GrSpatPhys::onEventClock));
        createInlets(1);
        createOutlets(3);
        if (p.getBool("run", false)) setRunning(true);
    }

    // ------------------------------------------------------------------ model
    int count() const { return world.count(); }
    bool valid(int i) const { return i >= 0 && i < count(); }

    double enclosureSize() const {
        const ps::Params& q = world.prm;
        if (q.shape == ps::Shape::Sphere) return q.radius;
        if (q.shape == ps::Shape::Box) return std::max({q.half.x, q.half.y, q.half.z});
        return 1.0;
    }

    void autoExtent() {
        if (!extent_auto) return;
        double e = 1.15 * enclosureSize();
        if (world.prm.shape == ps::Shape::Box) e = 1.05 * world.prm.half.norm();    // the corners, in perspective
        if (world.prm.shape == ps::Shape::None) {
            for (const auto& b : world.bodies) e = std::max(e, 1.15 * (b.p.norm() + b.r));
            e = std::max(e, 1.25);
        }
        extent = std::clamp(static_cast<float>(e), kMinExtent, kMaxExtent);
    }

    // new bodies stand on a horizontal ring at half the enclosure size
    void placeNew(int i, int n) {
        ps::Body& b = world.bodies[static_cast<size_t>(i)];
        const double a = 2.0 * M_PI * i / std::max(1, n);
        const double r = 0.5 * enclosureSize();
        b = ps::Body{};
        b.p = {-r * std::sin(a), r * std::cos(a), 0.0};
        b.m = def_mass;
        b.r = def_radius;
    }

    void setCount(int n) {
        n = std::clamp(n, 0, ps::kMaxBodies);
        const int old = count();
        world.resize(n);
        for (int i = old; i < n; ++i) placeNew(i, n);
        last_out.resize(static_cast<size_t>(n), ps::Vec3{1e9, 1e9, 1e9});
        last_active.resize(static_cast<size_t>(n), 2);
        flash.resize(static_cast<size_t>(n), 0.0f);
        trails.resize(static_cast<size_t>(n));
        if (n < old) queue.erase(std::remove_if(queue.begin(), queue.end(), [n](const Pending& pd) {
                                     return pd.e.i >= n || (pd.e.kind == ps::EventKind::Hit && pd.e.j >= n);
                                 }), queue.end());
        selected = std::clamp(selected, 0, std::max(0, n - 1));
    }

    // random positions inside the enclosure, speeds up to `speed`
    void randomize(double speed) {
        const double s = 0.8 * enclosureSize();
        std::uniform_real_distribution<double> u(-1.0, 1.0);
        for (auto& b : world.bodies) {
            if (b.fixed) continue;
            ps::Vec3 p;
            do p = {u(rng), u(rng), u(rng)};
            while (world.prm.shape == ps::Shape::Sphere && p.norm2() > 1.0);
            const ps::Params& q = world.prm;
            if (q.shape == ps::Shape::Box) b.p = {p.x * 0.8 * q.half.x, p.y * 0.8 * q.half.y, p.z * 0.8 * q.half.z};
            else b.p = p * s;
            ps::Vec3 v;
            do v = {u(rng), u(rng), u(rng)};
            while (v.norm2() > 1.0);
            b.v = v * speed;
        }
        world.confine();
    }

    void addBody(const ps::Vec3& p, bool output) {
        if (count() >= ps::kMaxBodies) {
            pd_error(this, "gr.spat.phys: at most %d bodies", ps::kMaxBodies);
            return;
        }
        setCount(count() + 1);
        world.bodies.back().p = p;
        world.confine();
        selected = count() - 1;
        if (output) {
            emitCount();
            emitSelect();
            emitPositions(false);
        }
        redraw();
    }

    // the bodies after i move down one index; the channel that empties is silenced
    void removeBody(int i, bool output) {
        if (!valid(i)) {
            pd_error(this, "gr.spat.phys: there is no body %d", i);
            return;
        }
        const int last = count() - 1;
        if (held == i) held = -1;
        else if (held > i) --held;
        world.bodies.erase(world.bodies.begin() + i);
        last_out.erase(last_out.begin() + i);
        last_active.erase(last_active.begin() + i);
        flash.erase(flash.begin() + i);
        trails.erase(trails.begin() + i);
        queue.erase(std::remove_if(queue.begin(), queue.end(), [i](const Pending& pd) {
                        return pd.e.i == i || (pd.e.kind == ps::EventKind::Hit && pd.e.j == i);
                    }), queue.end());
        for (auto& pd : queue) {
            if (pd.e.i > i) --pd.e.i;
            if (pd.e.kind == ps::EventKind::Hit && pd.e.j > i) --pd.e.j;
        }
        scheduleEvents();
        std::fill(last_out.begin() + i, last_out.end(), ps::Vec3{1e9, 1e9, 1e9});
        selected = std::clamp(selected, 0, std::max(0, count() - 1));
        if (output) {
            if (voices == 0) {
                t_atom a[2];
                SETFLOAT(&a[0], static_cast<t_float>(last));
                SETFLOAT(&a[1], 0.0f);
                outletAnything(OutPos, gensym("active"), 2, a);
            }
            emitCount();
            emitSelect();
            emitPositions(false);
        }
        redraw();
    }

    // shape none | sphere [R] | box [x [y z]] (full sizes of the box)
    bool setShape(const std::vector<gramsci::AtomValue>& w) {
        if (w.empty()) return false;
        ps::Params& q = world.prm;
        const std::string k = w[0].raw;
        auto num = [&](size_t i, double def) { return i < w.size() && !w[i].is_symbol ? static_cast<double>(w[i].f) : def; };
        if (k == "none") {
            q.shape = ps::Shape::None;
        } else if (k == "sphere") {
            q.shape = ps::Shape::Sphere;
            q.radius = std::clamp(num(1, q.radius), 0.01, static_cast<double>(sphere::kMaxRadius));
        } else if (k == "box") {
            q.shape = ps::Shape::Box;
            const double x = std::clamp(num(1, 2.0 * q.half.x), 0.02, 2.0 * sphere::kMaxRadius);
            const double y = std::clamp(num(2, w.size() == 2 ? x : 2.0 * q.half.y), 0.02, 2.0 * sphere::kMaxRadius);
            const double z = std::clamp(num(3, w.size() == 2 ? x : 2.0 * q.half.z), 0.02, 2.0 * sphere::kMaxRadius);
            q.half = {0.5 * x, 0.5 * y, 0.5 * z};
        } else {
            pd_error(this, "gr.spat.phys: unknown shape '%s' (none, sphere or box)", k.c_str());
            return false;
        }
        world.confine();
        autoExtent();
        return true;
    }

    std::string shapeText() const {
        const ps::Params& q = world.prm;
        std::ostringstream o;
        o << kShapeNames[static_cast<int>(q.shape)];
        if (q.shape == ps::Shape::Sphere) o << ' ' << sphere::compactText(static_cast<float>(q.radius));
        if (q.shape == ps::Shape::Box)
            o << ' ' << sphere::compactText(static_cast<float>(2.0 * q.half.x)) << ' '
              << sphere::compactText(static_cast<float>(2.0 * q.half.y)) << ' '
              << sphere::compactText(static_cast<float>(2.0 * q.half.z));
        return o.str();
    }

    // ------------------------------------------------------------------ clock
    void setRunning(bool on) {
        if (on == running) return;
        running = on;
        if (on) {
            out_acc = 1e9;                                 // positions go out on the first tick
            clock_delay(tick_clock, 0.0);
        } else {
            clock_unset(tick_clock);
            clock_unset(event_clock);
            queue.clear();
        }
        redraw();
    }

    static void onTickClock(GrSpatPhys* x) {
        gramsci::StateLock lk(x->stateMutex());
        x->tick();
    }

    static void onEventClock(GrSpatPhys* x) {
        gramsci::StateLock lk(x->stateMutex());
        const double now = clock_getlogicaltime();
        while (!x->queue.empty() && x->queue.front().at <= now) {
            const ps::Event e = x->queue.front().e;
            x->queue.pop_front();
            x->emitEvent(e);
        }
        x->scheduleEvents();
    }

    void scheduleEvents() {
        if (queue.empty()) clock_unset(event_clock);
        else clock_set(event_clock, queue.front().at);
    }

    // one tick: send the state the last step reached (it is "now"), then compute the next step
    void tick() {
        const double dt = 1.0 / rate;
        if (!field_raw.empty() && clock_gettimesince(field_time) > 1000.0 * field_hold) clearField();
        out_acc += dt;
        if (out_acc + 1e-9 >= 1.0 / outrate) {
            out_acc = std::min(out_acc - 1.0 / outrate, 1.0 / outrate);
            emitPositions(false);
        }
        std::vector<ps::Event> ev;
        world.step(dt, substeps, ev);
        std::stable_sort(ev.begin(), ev.end(), [](const ps::Event& a, const ps::Event& b) { return a.t < b.t; });
        for (const auto& e : ev) queue.push_back({clock_getsystimeafter(e.t * 1000.0), e});
        scheduleEvents();
        afterStep(dt);
        clock_delay(tick_clock, 1000.0 / rate);
    }

    // a manual step: impacts and positions go out now
    void manualStep(double dt) {
        std::vector<ps::Event> ev;
        world.step(dt, substeps, ev);
        std::stable_sort(ev.begin(), ev.end(), [](const ps::Event& a, const ps::Event& b) { return a.t < b.t; });
        for (const auto& e : ev) emitEvent(e);
        emitPositions(false);
        afterStep(dt);
    }

    void afterStep(double dt) {
        const float fade = static_cast<float>(dt / 0.25);
        for (auto& f : flash) f = std::max(0.0f, f - fade);
        if (show_trail) pushTrails();
        redraw();
    }

    void pushTrails() {
        for (int i = 0; i < count(); ++i) {
            const ps::Body& b = world.bodies[static_cast<size_t>(i)];
            auto& t = trails[static_cast<size_t>(i)];
            if (!b.active) {
                t.clear();
                continue;
            }
            t.push_back({static_cast<float>(b.p.x), static_cast<float>(b.p.y), static_cast<float>(b.p.z)});
            while (static_cast<int>(t.size()) > trail_len) t.pop_front();
        }
    }

    // ------------------------------------------------------------------ output
    void coords(const ps::Vec3& p, t_atom* a) const {
        if (out_mode == OutputMode::Xyz) {
            SETFLOAT(&a[0], static_cast<t_float>(p.x));
            SETFLOAT(&a[1], static_cast<t_float>(p.y));
            SETFLOAT(&a[2], static_cast<t_float>(p.z));
            return;
        }
        float az = 0.0f, el = 0.0f, r = 0.0f;
        sphere::worldToSpherical(static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z), az, el, r);
        SETFLOAT(&a[0], az);
        SETFLOAT(&a[1], el);
        SETFLOAT(&a[2], r);
    }

    t_symbol* posSelector() const { return gensym(out_mode == OutputMode::Xyz ? "xyz" : "pos"); }

    // body positions (only without @voices); `all` also sends those that did not move
    void emitPositions(bool all) {
        if (voices > 0) return;
        for (int i = 0; i < count(); ++i) {
            const ps::Body& b = world.bodies[static_cast<size_t>(i)];
            const char act = b.active ? 1 : 0;
            if (all || last_active[static_cast<size_t>(i)] != act) {
                t_atom a[2];
                SETFLOAT(&a[0], static_cast<t_float>(i));
                SETFLOAT(&a[1], act);
                outletAnything(OutPos, gensym("active"), 2, a);
                last_active[static_cast<size_t>(i)] = act;
            }
            if (!b.active) continue;
            ps::Vec3& last = last_out[static_cast<size_t>(i)];
            if (!all && (b.p - last).norm2() < 1e-12) continue;
            last = b.p;
            t_atom a[4];
            SETFLOAT(&a[0], static_cast<t_float>(i));
            coords(b.p, a + 1);
            outletAnything(OutPos, posSelector(), 4, a);
            if (facing_out) emitFacing(i);
        }
    }

    // facing <i> <deg> <speed>: angle between the motion of body i and the way to the listener (0: it comes
    // towards the centre, 90: it passes by, 180: it goes away), for [gr.phys.rad~]
    void emitFacing(int i) {
        const ps::Body& b = world.bodies[static_cast<size_t>(i)];
        const double sp = b.v.norm(), d = b.p.norm();
        if (sp < 1e-9 || d < 1e-9) return;               // standing still or at the centre: keep the last angle
        const double c = std::clamp(-b.v.dot(b.p) / (sp * d), -1.0, 1.0);
        t_atom a[3];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], static_cast<t_float>(std::acos(c) * 180.0 / M_PI));
        SETFLOAT(&a[2], static_cast<t_float>(sp));
        outletAnything(OutInfo, gensym("facing"), 3, a);
    }

    void emitEvent(const ps::Event& e) {
        if (!valid(e.i) || (e.kind == ps::EventKind::Hit && !valid(e.j))) return;
        flash[static_cast<size_t>(e.i)] = 1.0f;
        if (e.kind == ps::EventKind::Hit) flash[static_cast<size_t>(e.j)] = 1.0f;
        const float vel = static_cast<float>(e.vel) * velscale;
        const bool hit = e.kind == ps::EventKind::Hit;
        if (voices > 0) {
            const int k = next_voice;
            next_voice = (next_voice + 1) % voices;
            t_atom p[4];
            SETFLOAT(&p[0], static_cast<t_float>(k));
            coords(e.point, p + 1);
            outletAnything(OutPos, posSelector(), 4, p);
            t_atom a[5];
            SETFLOAT(&a[0], static_cast<t_float>(k));
            SETFLOAT(&a[1], vel);
            SETSYMBOL(&a[2], gensym(hit ? "hit" : "wall"));
            SETFLOAT(&a[3], static_cast<t_float>(e.i));
            SETFLOAT(&a[4], static_cast<t_float>(e.j));
            outletAnything(OutEvents, gensym("voice"), 5, a);
            return;
        }
        t_atom a[7];
        SETFLOAT(&a[0], static_cast<t_float>(e.i));
        SETFLOAT(&a[1], static_cast<t_float>(e.j));
        SETFLOAT(&a[2], vel);
        coords(e.point, a + 3);
        SETFLOAT(&a[6], static_cast<t_float>(e.mass));
        outletAnything(OutEvents, gensym(hit ? "hit" : "wall"), 7, a);
    }

    void emitCount() {
        t_atom a;
        SETFLOAT(&a, static_cast<t_float>(count()));
        outletAnything(OutInfo, gensym("count"), 1, &a);
    }

    void emitSelect() {
        t_atom a;
        SETFLOAT(&a, static_cast<t_float>(selected));
        outletAnything(OutInfo, gensym("select"), 1, &a);
    }

    void emitEnergy() {
        t_atom a[3];
        const double k = world.kinetic(), u = world.potential();
        SETFLOAT(&a[0], static_cast<t_float>(k));
        SETFLOAT(&a[1], static_cast<t_float>(u));
        SETFLOAT(&a[2], static_cast<t_float>(k + u));
        outletAnything(OutInfo, gensym("energy"), 3, a);
    }

    void emitBody(int i) {
        const ps::Body& b = world.bodies[static_cast<size_t>(i)];
        t_atom a[11];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], static_cast<t_float>(b.p.x));
        SETFLOAT(&a[2], static_cast<t_float>(b.p.y));
        SETFLOAT(&a[3], static_cast<t_float>(b.p.z));
        SETFLOAT(&a[4], static_cast<t_float>(b.v.x));
        SETFLOAT(&a[5], static_cast<t_float>(b.v.y));
        SETFLOAT(&a[6], static_cast<t_float>(b.v.z));
        SETFLOAT(&a[7], static_cast<t_float>(b.m));
        SETFLOAT(&a[8], static_cast<t_float>(b.r));
        SETFLOAT(&a[9], b.fixed ? 1.0f : 0.0f);
        SETFLOAT(&a[10], b.active ? 1.0f : 0.0f);
        outletAnything(OutInfo, gensym("body"), 11, a);
    }

    void outputAll() {
        emitCount();
        emitSelect();
        emitPositions(true);
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { outputAll(); }
    void onFloat(int, float f) { setRunning(f != 0.0f); }
    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (s) handle(s->s_name, argc, argv, true);
    }

    // applies `fn` to body i, or to all with `*`; returns false when the index is wrong
    template <typename Fn>
    bool forBodies(const t_atom& at, Fn fn) {
        if (at.a_type == A_SYMBOL && std::strcmp(at.a_w.w_symbol->s_name, "*") == 0) {
            for (auto& b : world.bodies) fn(b);
            return true;
        }
        const int i = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&at)));
        if (!valid(i)) {
            pd_error(this, "gr.spat.phys: there is no body %d", i);
            return false;
        }
        fn(world.bodies[static_cast<size_t>(i)]);
        return true;
    }

    // ------------------------------------------------------------------ flow field
    void clearField() {
        field_raw.clear();
        field_on.clear();
        world.field.clear();
        redraw();
    }

    // a point of the camera image onto the room plane (position) and its velocity (direction)
    ps::Vec3 mapPoint(float x, float y) const { return mapDir((x - origin_x) * field_scale, (y - origin_y) * field_scale); }

    ps::Vec3 mapDir(float x, float y) const {
        if (field_flip) x = -x;
        const double a = field_rotate * M_PI / 180.0, c = std::cos(a), s = std::sin(a);
        return {c * x - s * y, s * x + c * y, 0.0};
    }

    // the sources the simulation sees: only the speed above the threshold pushes
    void remapField() {
        world.field.clear();
        field_on.assign(field_raw.size(), 0);
        for (size_t k = 0; k < field_raw.size(); ++k) {
            const RawSource& r = field_raw[k];
            const double sp = std::hypot(r.vx, r.vy);
            if (!(sp > field_thresh)) continue;
            field_on[k] = 1;
            world.field.push_back({mapPoint(r.x, r.y), mapDir(r.vx, r.vy) * ((sp - field_thresh) / sp)});
        }
    }

    // field <stride> <offset> <values...>: x y vx vy at `offset` inside every block of `stride` numbers
    void setField(int argc, t_atom* argv) {
        if (argc < 2) {
            clearField();
            return;
        }
        const int stride = static_cast<int>(atom_getfloat(&argv[0])), offset = static_cast<int>(atom_getfloat(&argv[1]));
        if (stride < 4 || offset < 0 || offset + 4 > stride) {
            pd_error(this, "gr.spat.phys: field needs <stride> <offset> with offset + 4 <= stride");
            return;
        }
        field_raw.clear();
        for (int b = 2; b + stride <= argc; b += stride) {
            const t_atom* v = argv + b + offset;
            field_raw.push_back({atom_getfloat(v), atom_getfloat(v + 1), atom_getfloat(v + 2), atom_getfloat(v + 3)});
        }
        field_time = clock_getlogicaltime();
        remapField();
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(world.field.size()));
        SETFLOAT(&a[1], static_cast<t_float>(field_raw.size()));
        outletAnything(OutInfo, gensym("field"), 2, a);
    }

    void handle(const std::string& sel, int argc, t_atom* argv, bool output) {
        const auto words = sphere::toAtomValues(argc, argv);
        auto num = [&](int i, float def = 0.0f) {
            return i >= 0 && i < argc && argv[i].a_type == A_FLOAT ? atom_getfloat(&argv[i]) : def;
        };
        auto vec = [&](int from) { return ps::Vec3{num(from), num(from + 1), num(from + 2)}; };
        ps::Params& q = world.prm;
        bool moved = false;            // a body was placed by hand: send its position

        if (sel == "set") {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL) handle(words[0].raw, argc - 1, argv + 1, false);
        } else if (sel == "run") {
            setRunning(argc == 0 ? !running : num(0) != 0.0f);
        } else if (sel == "start") {
            setRunning(true);
        } else if (sel == "stop") {
            setRunning(false);
        } else if (sel == "step") {
            manualStep(argc >= 1 ? std::max(0.0f, num(0)) : 1.0 / rate);
        } else if (sel == "rate" && argc >= 1) {
            const bool same = outrate == rate;
            rate = std::clamp(num(0), 1.0f, 1000.0f);
            if (same) outrate = rate;
        } else if (sel == "outrate" && argc >= 1) {
            outrate = std::clamp(num(0), 1.0f, 1000.0f);
        } else if (sel == "substeps" && argc >= 1) {
            substeps = std::clamp(static_cast<int>(num(0)), 1, 64);
        } else if (sel == "facing") {
            facing_out = argc == 0 || num(0) != 0.0f;
        } else if (sel == "velscale" && argc >= 1) {
            velscale = num(0);
        } else if (sel == "voices" && argc >= 1) {
            voices = std::clamp(static_cast<int>(num(0)), 0, kMaxVoices);
            next_voice = 0;
        } else if (sel == "output" && argc >= 1) {
            out_mode = words[0].raw == "xyz" || num(0) == 1.0f ? OutputMode::Xyz : OutputMode::Polar;
            std::fill(last_out.begin(), last_out.end(), ps::Vec3{1e9, 1e9, 1e9});
        } else if ((sel == "bodies" || sel == "count") && argc >= 1) {
            setCount(static_cast<int>(num(0)));
            if (output) {
                emitCount();
                emitPositions(true);
            }
        } else if (sel == "body" && argc >= 4) {
            if (forBodies(argv[0], [&](ps::Body& b) {
                    b.p = vec(1);
                    if (argc >= 7) b.v = vec(4);
                    if (argc >= 8) b.m = std::max(1e-6f, num(7));
                    if (argc >= 9) b.r = std::max(0.0f, num(8));
                }))
                moved = true;
        } else if (sel == "xyz" && argc >= 4) {
            moved = forBodies(argv[0], [&](ps::Body& b) { b.p = vec(1); });
        } else if (sel == "pos" && argc >= 3) {
            moved = forBodies(argv[0], [&](ps::Body& b) {
                float x = 0.0f, y = 0.0f, z = 0.0f;
                sphere::sphericalToWorld(num(1), num(2), num(3, 1.0f), x, y, z);
                b.p = {x, y, z};
            });
        } else if (sel == "vel" && argc >= 4) {
            forBodies(argv[0], [&](ps::Body& b) { b.v = vec(1); });
        } else if (sel == "kick" && argc >= 4) {
            forBodies(argv[0], [&](ps::Body& b) {
                if (!b.fixed) b.v += vec(1);
            });
        } else if (sel == "mass" && argc >= 2) {
            forBodies(argv[0], [&](ps::Body& b) { b.m = std::max(1e-6f, num(1)); });
        } else if (sel == "mass" && argc == 1) {
            def_mass = std::max(1e-6f, num(0));
        } else if (sel == "radius" && argc >= 2) {
            moved = forBodies(argv[0], [&](ps::Body& b) { b.r = std::max(0.0f, num(1)); });
        } else if (sel == "radius" && argc == 1) {
            def_radius = std::max(0.0f, num(0));
        } else if (sel == "fixed" && argc >= 1) {
            forBodies(argv[0], [&](ps::Body& b) {
                b.fixed = argc < 2 || num(1) != 0.0f;
                if (b.fixed) b.v = {};
            });
        } else if (sel == "active" && argc >= 1) {
            forBodies(argv[0], [&](ps::Body& b) { b.active = argc < 2 || num(1) != 0.0f; });
            if (output) emitPositions(false);
        } else if (sel == "add") {
            addBody(argc >= 3 ? vec(0) : ps::Vec3{}, output);
            if (argc >= 6) world.bodies.back().v = vec(3);
        } else if (sel == "remove") {
            removeBody(argc >= 1 ? static_cast<int>(num(0)) : selected, output);
        } else if (sel == "freeze") {
            for (auto& b : world.bodies) b.v = {};
        } else if (sel == "shape") {
            setShape(words);
            moved = true;
        } else if ((sel == "G" || sel == "mutual") && argc >= 1) {
            q.G = num(0);
        } else if (sel == "softening" && argc >= 1) {
            q.softening = std::max(0.0f, num(0));
        } else if (sel == "gravity" && argc >= 1) {
            q.gravity = argc >= 3 ? vec(0) : ps::Vec3{0.0, 0.0, num(0)};
        } else if (sel == "spring" && argc >= 1) {
            q.spring = num(0);
        } else if (sel == "drag" && argc >= 1) {
            q.drag = std::max(0.0f, num(0));
        } else if (sel == "restitution" && argc >= 1) {
            q.restitution = std::clamp(num(0), 0.0f, 1.0f);
        } else if (sel == "wallrest" && argc >= 1) {
            q.wall_restitution = std::clamp(num(0), 0.0f, 1.0f);
        } else if (sel == "friction" && argc >= 1) {
            q.wall_friction = std::clamp(num(0), 0.0f, 1.0f);
        } else if (sel == "collide") {
            q.collide = argc == 0 || num(0) != 0.0f;
        } else if (sel == "minvel" && argc >= 1) {
            q.min_vel = std::max(0.0f, num(0));
        } else if (sel == "planar") {
            q.planar = argc == 0 || num(0) != 0.0f;
            moved = q.planar;
        } else if (sel == "field") {
            if (argc >= 1 && words[0].raw == "clear") clearField();
            else setField(argc, argv);
        } else if (sel == "origin" && argc >= 2) {
            origin_x = num(0);
            origin_y = num(1);
            remapField();
        } else if (sel == "fieldgain" && argc >= 1) {
            q.field_gain = num(0);
        } else if (sel == "fieldradius" && argc >= 1) {
            q.field_radius = std::max(0.0f, num(0));
        } else if (sel == "fieldscale" && argc >= 1) {
            field_scale = num(0);
            remapField();
        } else if (sel == "fieldrotate" && argc >= 1) {
            field_rotate = num(0);
            remapField();
        } else if (sel == "fieldflip") {
            field_flip = argc == 0 || num(0) != 0.0f;
            remapField();
        } else if (sel == "fieldthresh" && argc >= 1) {
            field_thresh = std::max(0.0f, num(0));
            remapField();
        } else if (sel == "fieldhold" && argc >= 1) {
            field_hold = std::max(0.0f, num(0));
        } else if (sel == "figure8") {
            world.figureEight(argc >= 1 ? num(0, 0.5f) : 0.5);
            for (auto& b : world.bodies) b.r = def_radius;
            q.softening = 0.0;
            setCount(3);
            autoExtent();
            moved = true;
            if (output) emitCount();
        } else if (sel == "random") {
            randomize(argc >= 1 ? num(0) : 0.5);
            moved = true;
        } else if (sel == "seed" && argc >= 1) {
            seed = static_cast<unsigned>(num(0));
            rng.seed(seed);
        } else if (sel == "reset") {
            const ps::Params keep = world.prm;
            world = initial;
            if (argc >= 1 && words[0].raw == "bodies") world.prm = keep;      // only the bodies
            queue.clear();
            clock_unset(event_clock);
            setCount(count());
            for (auto& t : trails) t.clear();
            autoExtent();
            if (output) outputAll();
        } else if (sel == "snapshot") {
            initial = world;                       // `reset` comes back here
        } else if (sel == "select" && argc >= 1) {
            selected = std::clamp(static_cast<int>(num(0)), 0, std::max(0, count() - 1));
            if (output) emitSelect();
        } else if (sel == "dump") {
            emitCount();
            for (int i = 0; i < count(); ++i) emitBody(i);
            emitEnergy();
        } else if (sel == "energy") {
            emitEnergy();
        } else if (sel == "view" && argc >= 1) {
            for (int i = 0; i < 4; ++i)
                if (words[0].raw == kViews[i]) cam.setPreset(static_cast<sphere::ViewPreset>(i));
        } else if (sel == "cam" && argc >= 2) {
            cam.preset = sphere::ViewPreset::View3D;
            cam.ortho = false;
            cam.yaw = sphere::wrap180(num(0));
            cam.pitch = std::clamp(num(1), -89.9f, 89.9f);
        } else if (sel == "extent" && argc >= 1) {
            if (words[0].raw == "auto") {
                extent_auto = true;
                autoExtent();
            } else {
                extent = std::clamp(num(0, extent), kMinExtent, kMaxExtent);
                extent_auto = false;
            }
        } else if (sel == "trail") {
            show_trail = argc == 0 || num(0) != 0.0f;
            for (auto& t : trails) t.clear();
        } else if (sel == "traillen" && argc >= 1) {
            trail_len = std::clamp(static_cast<int>(num(0)), 2, kMaxTrail);
        } else if (sel == "labels") {
            show_labels = argc == 0 || num(0) != 0.0f;
        } else if (sel == "head") {
            show_head = argc == 0 || num(0) != 0.0f;
        } else if (sel == "label") {
            st.label = gramsci::atomsToText(argc, argv);
        } else if ((sel == "fps" || sel == "guifps") && argc >= 1) {
            fps = std::clamp(num(0), 1.0f, 120.0f);
            setGuiFps(fps);
        } else if (sel == "size" && argc >= 2) {
            setSize(num(0), num(1));
        } else if (sel == "dark") {
            clearThemeName();
            st.palette(argc == 0 ? !st.dark : num(0) != 0.0f);
        } else if (sel == "collapsed") {
            plane::setExpanded(*this, st, !(argc == 0 ? st.expanded : num(0) != 0.0f));
            return;
        } else if (sel == "expanded") {
            plane::setExpanded(*this, st, argc == 0 ? !st.expanded : num(0) != 0.0f);
            return;
        } else if (st.message(sel, argc, argv)) {
            st.showBar = false;
        } else {
            pd_error(this, "gr.spat.phys: unknown message '%s'", sel.c_str());
            return;
        }
        if (moved) {
            world.confine();
            if (output && !running) emitPositions(false);
        }
        if (restoringState()) initial = world;
        redraw();
    }

    // ------------------------------------------------------------------ mouse
    plane::Layout lay() const {
        return plane::layout(static_cast<float>(width()), static_cast<float>(height()), st, -extent, -extent,
                             2.0f * extent, false);
    }

    int hitBody(float x, float y) const {
        const sphere::SphereGeom sg = sphere::makeGeom(lay(), extent);
        int best = -1;
        float bestZ = -1e9f;
        for (int i = 0; i < count(); ++i) {
            const ps::Body& b = world.bodies[static_cast<size_t>(i)];
            if (!b.active) continue;
            const sphere::Proj pr = project(sg, b.p);
            const float rad = std::max(5.0f, bodyPx(sg, pr, b.r)) + 3.0f;
            if (std::hypot(x - pr.sx, y - pr.sy) <= rad && pr.camZ > bestZ) {
                best = i;
                bestZ = pr.camZ;
            }
        }
        return best;
    }

    static double nowSec() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // pixels per world unit at the depth of a projected point
    float pxPerUnit(const sphere::SphereGeom& sg, const sphere::Proj& pr) const {
        return std::max(1e-3f, sg.unitR / sg.extent * pr.persp);
    }

    // the point under the mouse on the plane facing the camera through the origin
    ps::Vec3 pointAt(float x, float y) const {
        const sphere::SphereGeom sg = sphere::makeGeom(lay(), extent);
        sphere::Vec3f right, up, eye;
        cam.basis(right, up, eye);
        const float s = std::max(1e-3f, sg.unitR / sg.extent);
        const float du = (x - sg.cx) / s, dv = -(y - sg.cy) / s;
        return {right.x * du + up.x * dv, right.y * du + up.y * dv, right.z * du + up.z * dv};
    }

    void mousePressed(float x, float y, int, int mods) {
        const plane::Layout L = lay();
        const bool dbl = clicks.press(x, y);
        const bool alt = plane::altDown(mods, isPlugDataBackend());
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
                    return;
                }
            }
            if (chip_x1 > chip_x0 && x >= chip_x0 && x <= chip_x1) setRunning(!running);
            return;
        }
        const int hi = hitBody(x, y);
        if (hi >= 0) {
            if (dbl) {
                if (alt) {
                    removeBody(hi, true);
                } else {
                    ps::Body& b = world.bodies[static_cast<size_t>(hi)];
                    b.fixed = !b.fixed;
                    if (b.fixed) b.v = {};
                    redraw();
                }
                return;
            }
            selected = hi;
            emitSelect();
            grab(hi, alt);
            redraw();
            return;
        }
        if (dbl) {
            addBody(pointAt(x, y), true);
            return;
        }
        drag = Drag::Orbit;
        cam_yaw0 = cam.yaw;
        cam_pitch0 = cam.pitch;
    }

    void grab(int i, bool depth) {
        ps::Body& b = world.bodies[static_cast<size_t>(i)];
        drag = Drag::Body;
        held = i;
        held_was_fixed = b.fixed;
        depth_drag = depth;
        held_p0 = b.p;
        b.fixed = true;                 // the simulation leaves it where the hand puts it
        b.v = {};
        held_track.clear();
        held_track.push_back({nowSec(), b.p});
    }

    // the hand's speed over the last ~60 ms
    ps::Vec3 handVelocity() const {
        if (held_track.size() < 2) return {};
        const Sample& a = held_track.front();
        const Sample& b = held_track.back();
        const double dt = b.t - a.t;
        if (dt < 1e-3) return {};
        ps::Vec3 v = (b.p - a.p) * (1.0 / dt);
        const double vmax = 20.0 * enclosureSize();
        const double n = v.norm();
        if (n > vmax) v *= vmax / n;
        return v;
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (drag == Drag::Orbit) {
            cam.orbitDelta(x - press_x, y - press_y, cam_yaw0, cam_pitch0);
            redraw();
            return;
        }
        if (drag != Drag::Body || !valid(held)) return;
        const sphere::SphereGeom sg = sphere::makeGeom(lay(), extent);
        const float s = pxPerUnit(sg, project(sg, held_p0));
        sphere::Vec3f right, up, eye;
        cam.basis(right, up, eye);
        ps::Body& b = world.bodies[static_cast<size_t>(held)];
        const double dx = (x - press_x) / s, dy = -(y - press_y) / s;
        if (depth_drag) {
            b.p = held_p0 + ps::Vec3{eye.x, eye.y, eye.z} * dy;          // Alt: toward or away from the camera
        } else {
            b.p = held_p0 + ps::Vec3{right.x, right.y, right.z} * dx + ps::Vec3{up.x, up.y, up.z} * dy;
        }
        world.confine();
        const double t = nowSec();
        held_track.push_back({t, b.p});
        while (held_track.size() > 2 && t - held_track.front().t > 0.06) held_track.pop_front();
        b.v = handVelocity();           // what the others feel when it hits them
        if (!running) emitPositions(false);
        redraw();
    }

    void mouseReleased(float, float, int) {
        if (drag == Drag::Body && valid(held)) {
            ps::Body& b = world.bodies[static_cast<size_t>(held)];
            b.fixed = held_was_fixed;
            const bool stale = held_track.empty() || nowSec() - held_track.back().t > 0.08;   // held still: no throw
            b.v = (b.fixed || stale) ? ps::Vec3{} : handVelocity();
        }
        held = -1;
        drag = Drag::None;
    }

    void onResized(int, int h) {
        if (st.expanded && h >= 80) st.expandedH = h;
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ draw
    sphere::Proj project(const sphere::SphereGeom& sg, const ps::Vec3& p) const {
        return cam.project(static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z), sg.cx, sg.cy,
                           sg.unitR, sg.extent);
    }

    static float bodyPx(const sphere::SphereGeom& sg, const sphere::Proj& pr, double r) {
        return static_cast<float>(r) * sg.unitR / sg.extent * pr.persp;
    }

    void drawPolyline(Graphics& g, const sphere::SphereGeom& sg, const std::vector<ps::Vec3>& pts, const Color& col,
                      float width) {
        for (size_t i = 1; i < pts.size(); ++i) {
            const sphere::Proj a = project(sg, pts[i - 1]), b = project(sg, pts[i]);
            g.setColor(col.withAlpha(col.a / 255.0f * (0.35f + 0.65f * 0.5f * (a.depth + b.depth))));
            g.drawLine(a.sx, a.sy, b.sx, b.sy, width);
        }
    }

    void drawEnclosure(Graphics& g, const sphere::SphereGeom& sg) {
        const ps::Params& q = world.prm;
        const Color col = st.text.withAlpha(0.42f);
        if (q.shape == ps::Shape::Sphere) {
            const double R = q.radius;
            // silhouette: the outline the sphere shows from the camera
            const sphere::Proj c = cam.project(0.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
            const float rpx = static_cast<float>(R) * sg.unitR / sg.extent * c.persp;
            g.setColor(st.text.withAlpha(0.06f));
            g.fillEllipse(c.sx - rpx, c.sy - rpx, 2.0f * rpx, 2.0f * rpx);
            g.setColor(st.text.withAlpha(0.3f));
            g.strokeEllipse(c.sx - rpx, c.sy - rpx, 2.0f * rpx, 2.0f * rpx, 1.0f);
            constexpr int N = 72;
            for (int c = 0; c < 3; ++c) {
                std::vector<ps::Vec3> pts;
                for (int k = 0; k <= N; ++k) {
                    const double a = 2.0 * M_PI * k / N, ca = R * std::cos(a), sa = R * std::sin(a);
                    pts.push_back(c == 0 ? ps::Vec3{ca, sa, 0.0} : c == 1 ? ps::Vec3{ca, 0.0, sa} : ps::Vec3{0.0, ca, sa});
                }
                drawPolyline(g, sg, pts, c == 0 ? col : col.withAlpha(0.22f), c == 0 ? 1.2f : 1.0f);
            }
        } else if (q.shape == ps::Shape::Box) {
            const ps::Vec3 h = q.half;
            auto corner = [&](int k) {
                return ps::Vec3{(k & 1) ? h.x : -h.x, (k & 2) ? h.y : -h.y, (k & 4) ? h.z : -h.z};
            };
            for (int a = 0; a < 8; ++a)
                for (int bit : {1, 2, 4}) {
                    const int b = a | bit;
                    if (b == a) continue;
                    const bool floor = !(a & 4) && !(b & 4);
                    drawPolyline(g, sg, {corner(a), corner(b)}, floor ? col.withAlpha(0.6f) : col.withAlpha(0.32f),
                                 floor ? 1.4f : 1.0f);
                }
        }
    }

    // the field: every point of the last list, the ones above the threshold brighter, with an arrow head
    void drawField(Graphics& g, const sphere::SphereGeom& sg) {
        if (field_raw.empty()) return;
        const float k = 0.25f * field_scale;                       // arrow length per unit of speed
        for (size_t i = 0; i < field_raw.size(); ++i) {
            const RawSource& r = field_raw[i];
            const bool on = i < field_on.size() && field_on[i];
            const ps::Vec3 p0 = mapPoint(r.x, r.y), d = mapDir(r.vx, r.vy) * k, p1 = p0 + d;
            const sphere::Proj a = project(sg, p0), b = project(sg, p1);
            const Color col = on ? st.hl.withAlpha(0.9f) : st.text.withAlpha(0.25f);
            g.setColor(col);
            g.drawLine(a.sx, a.sy, b.sx, b.sy, on ? 1.6f : 1.0f);
            const float dx = b.sx - a.sx, dy = b.sy - a.sy, len = std::hypot(dx, dy);
            if (len < 3.0f) {
                g.fillEllipse(a.sx - 1.5f, a.sy - 1.5f, 3.0f, 3.0f);
                continue;
            }
            const float ux = dx / len, uy = dy / len, h = std::min(6.0f, 0.4f * len);
            g.drawLine(b.sx, b.sy, b.sx - h * (ux - 0.5f * uy), b.sy - h * (uy + 0.5f * ux), on ? 1.6f : 1.0f);
            g.drawLine(b.sx, b.sy, b.sx - h * (ux + 0.5f * uy), b.sy - h * (uy - 0.5f * ux), on ? 1.6f : 1.0f);
        }
    }

    void draw(Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const plane::Layout L = lay();
        const sphere::SphereGeom sg = sphere::makeGeom(L, extent);
        plane::drawFrame(g, W, H, st, !isPlugDataBackend());
        std::string chip = std::to_string(count()) + (running ? " run" : " stop");
        if (!st.expanded) {
            if (L.headerH > 0.0f) {
                float c0 = 0.0f, c1 = 0.0f;
                sphere::drawHeaderWithViews(*this, g, L, st, W, st.label, chip, cam.preset, c0, c1);
                chip_x0 = c0;
                chip_x1 = c1;
            }
            return;
        }

        drawEnclosure(g, sg);
        drawField(g, sg);
        if (show_trail)
            for (int i = 0; i < count(); ++i)
                if (world.bodies[static_cast<size_t>(i)].active)
                    sphere::drawTrail3D(g, cam, sg, trails[static_cast<size_t>(i)], st.of(i));

        struct Item {
            int idx;
            float camZ;
            sphere::Proj pr;
        };
        std::vector<Item> items;
        items.reserve(world.bodies.size() + 1);
        const sphere::Proj center = cam.project(0.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        if (show_head) items.push_back({-1, center.camZ, center});
        for (int i = 0; i < count(); ++i) {
            const ps::Body& b = world.bodies[static_cast<size_t>(i)];
            if (!b.active) continue;
            const sphere::Proj pr = project(sg, b.p);
            items.push_back({i, pr.camZ + 1e-4f, pr});
        }
        std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.camZ < b.camZ; });

        const bool labels = show_labels && count() <= 32;
        for (const auto& it : items) {
            if (it.idx < 0) {
                sphere::drawListenerHead(g, cam, sg, st);
                continue;
            }
            const ps::Body& b = world.bodies[static_cast<size_t>(it.idx)];
            const Color col = st.of(it.idx);
            const float alpha = 0.5f + 0.5f * it.pr.depth;
            const float rad = std::max(2.5f, bodyPx(sg, it.pr, b.r));
            if (b.fixed) {
                g.setColor(col.withAlpha(0.25f * alpha));
                g.fillEllipse(it.pr.sx - rad, it.pr.sy - rad, 2.0f * rad, 2.0f * rad);
                g.setColor(col.withAlpha(alpha));
                g.strokeEllipse(it.pr.sx - rad, it.pr.sy - rad, 2.0f * rad, 2.0f * rad, 1.6f);
            } else {
                g.setColor(col.withAlpha(alpha));
                g.fillEllipse(it.pr.sx - rad, it.pr.sy - rad, 2.0f * rad, 2.0f * rad);
            }
            const float f = flash[static_cast<size_t>(it.idx)];
            if (f > 0.0f) {
                const float fr = rad + 3.0f + 10.0f * (1.0f - f);
                g.setColor(st.hl.withAlpha(0.9f * f));
                g.strokeEllipse(it.pr.sx - fr, it.pr.sy - fr, 2.0f * fr, 2.0f * fr, 1.5f);
            }
            if (it.idx == selected) {
                const float sr = rad + 2.5f;
                g.setColor(st.text.withAlpha(0.8f));
                g.strokeEllipse(it.pr.sx - sr, it.pr.sy - sr, 2.0f * sr, 2.0f * sr, 1.0f);
            }
            if (labels) {
                g.setColor(st.text.withAlpha(0.75f * alpha));
                g.drawText(std::to_string(it.idx), it.pr.sx + rad + 2.0f, it.pr.sy - 11.0f, 30.0f, 8.0f);
            }
        }
        if (world.prm.shape == ps::Shape::Sphere && std::fabs(world.prm.radius - 1.0) < 1e-6)
            sphere::drawCardinalLabels(*this, g, cam, sg, st);

        if (L.headerH > 0.0f) {
            float c0 = 0.0f, c1 = 0.0f;
            sphere::drawHeaderWithViews(*this, g, L, st, W, st.label, chip, cam.preset, c0, c1);
            chip_x0 = c0;
            chip_x1 = c1;
        }
    }

    // ------------------------------------------------------------------ state & properties
    // bodies and selection: what the patch (@keep) and presets store
    void writeContent(StateWriter& w) {
        w.msg("set", Atoms().s("bodies").f(static_cast<float>(count())));
        for (int i = 0; i < count(); ++i) {
            const ps::Body& b = world.bodies[static_cast<size_t>(i)];
            w.msg("set", Atoms().s("body").f(static_cast<float>(i))
                             .f(static_cast<float>(b.p.x)).f(static_cast<float>(b.p.y)).f(static_cast<float>(b.p.z))
                             .f(static_cast<float>(b.v.x)).f(static_cast<float>(b.v.y)).f(static_cast<float>(b.v.z))
                             .f(static_cast<float>(b.m)).f(static_cast<float>(b.r)));
            if (b.fixed) w.msg("set", Atoms().s("fixed").f(static_cast<float>(i)).f(1.0f));
            if (!b.active) w.msg("set", Atoms().s("active").f(static_cast<float>(i)).f(0.0f));
        }
        w.msg("set", Atoms().s("select").f(static_cast<float>(selected)));
    }

    void saveState(StateWriter& w) {
        writeContent(w);
        if (cam.preset == sphere::ViewPreset::View3D) w.msg("set", Atoms().s("cam").f(cam.yaw).f(cam.pitch));
        else w.msg("set", Atoms().s("view").s(kViews[static_cast<int>(cam.preset)]));
    }

    void savePreset(StateWriter& w) { writeContent(w); }
    void presetOutput() { outputAll(); }

    bool savesProperty(const std::string& m) const {
        return m != "set_count" && m != "set_select" && m != "set_view" && m != "set_running";
    }

    std::string propertyArgName(const std::string& m) const {
        if (m == "set_count") return "bodies";
        if (m == "set_select") return "";
        return m.rfind("set_", 0) == 0 ? m.substr(4) : m;
    }

    std::string gravityText() const {
        const ps::Vec3& v = world.prm.gravity;
        return sphere::compactText(static_cast<float>(v.x)) + " " + sphere::compactText(static_cast<float>(v.y)) + " " +
               sphere::compactText(static_cast<float>(v.z));
    }

    std::string declared_shape, declared_gravity;

    void declareProperties(PropertyBuilder& b) {
        if (!b.state) {
            declared_shape = shapeText();
            declared_gravity = gravityText();
        }
        const ps::Params& q = world.prm;
        b.section("Simulation");
        b.addBool("Running", "set_running", running);
        b.addFloat("Rate (steps/s)", "set_rate", rate, 1.0f, 1000.0f);
        b.addInt("Substeps", "set_substeps", substeps, 1, 64);
        b.addFloat("Output rate (msgs/s)", "set_outrate", outrate, 1.0f, 1000.0f);

        b.section("Bodies");
        b.addInt("Number of bodies", "set_count", count(), 0, ps::kMaxBodies);
        b.addInt("Selected body", "set_select", selected, 0, ps::kMaxBodies - 1);
        b.addFloat("Default mass", "set_mass", static_cast<float>(def_mass), 0.0f, 1000.0f);
        b.addFloat("Default radius", "set_radius", static_cast<float>(def_radius), 0.0f, 10.0f);

        b.section("Space and forces");
        b.addText("Shape (none | sphere R | box x y z)", "set_shape", declared_shape.c_str());
        b.addFloat("Mutual gravity G", "set_G", static_cast<float>(q.G), 0.0f, 100.0f);
        b.addFloat("Softening", "set_softening", static_cast<float>(q.softening), 0.0f, 10.0f);
        b.addText("Gravity (gx gy gz)", "set_gravity", declared_gravity.c_str());
        b.addFloat("Central spring", "set_spring", static_cast<float>(q.spring), -100.0f, 100.0f);
        b.addFloat("Drag (1/s)", "set_drag", static_cast<float>(q.drag), 0.0f, 100.0f);

        b.section("Plane and flow field");
        b.addBool("Planar (z = 0)", "set_planar", q.planar);
        b.addFloat("Field gain", "set_fieldgain", static_cast<float>(q.field_gain), -1000.0f, 1000.0f);
        b.addFloat("Field threshold (speed)", "set_fieldthresh", field_thresh, 0.0f, 100.0f);
        b.addFloat("Field reach (radius)", "set_fieldradius", static_cast<float>(q.field_radius), 0.0f, 10.0f);
        b.addFloat("Field scale (image to room)", "set_fieldscale", field_scale, -100.0f, 100.0f);
        b.addFloat("Field rotation (deg)", "set_fieldrotate", field_rotate, -360.0f, 360.0f);
        b.addBool("Field mirror (left/right)", "set_fieldflip", field_flip);
        b.addFloat("Field hold (s)", "set_fieldhold", field_hold, 0.0f, 10.0f);

        b.section("Collisions");
        b.addBool("Body collisions", "set_collide", q.collide);
        b.addFloat("Restitution (bodies)", "set_restitution", static_cast<float>(q.restitution), 0.0f, 1.0f);
        b.addFloat("Restitution (walls)", "set_wallrest", static_cast<float>(q.wall_restitution), 0.0f, 1.0f);
        b.addFloat("Wall friction", "set_friction", static_cast<float>(q.wall_friction), 0.0f, 1.0f);
        b.addFloat("Minimum impact speed", "set_minvel", static_cast<float>(q.min_vel), 0.0f, 100.0f);

        b.section("Output");
        b.addCombo("Coordinates", "set_output", static_cast<int>(out_mode), {"polar", "xyz"});
        b.addInt("Voices (0 = one per body)", "set_voices", voices, 0, kMaxVoices);
        b.addFloat("Velocity scale", "set_velscale", velscale, 0.0f, 100.0f);
        b.addBool("Facing angle (outlet 2)", "set_facing", facing_out);

        b.section("View");
        b.addText("Label", "set_label", st.label.c_str());
        b.addCombo("View preset", "set_view", static_cast<int>(cam.preset), {"3d", "top", "front", "side"});
        b.addFloat("Extent (0 = auto)", "set_extent", extent_auto ? 0.0f : extent, 0.0f, kMaxExtent);
        b.addBool("Trails", "set_trail", show_trail);
        b.addInt("Trail length (steps)", "set_traillen", trail_len, 2, kMaxTrail);
        b.addBool("Labels", "set_labels", show_labels);
        b.addBool("Listener head", "set_head", show_head);
        b.addBool("Header", "set_header", st.showHeader);
        b.addBool("Collapsed", "set_collapsed", !st.expanded);
        b.addFloat("GUI fps", "set_fps", fps, 1.0f, 120.0f);

        b.section("Colors");
        themeProperty(b);
        st.colorProperties(b);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || std::string(method).rfind("set_", 0) != 0) return;
        const std::string m = std::string(method).substr(4);
        gramsci::StateLock lk(stateMutex());
        if (m == "label") {
            st.label = gramsci::atomsToText(argc, argv);
            redraw();
            return;
        }
        if (argc < 1) return;
        if (m == "shape" || m == "gravity") {
            const std::string text = gramsci::atomsToText(argc, argv);
            std::string& declared = m == "shape" ? declared_shape : declared_gravity;
            if (text == declared) return;       // an untouched field
            declared = text;
        } else if (m == "running") {
            setRunning(atom_getfloat(&argv[0]) != 0.0f);
            return;
        } else if (m == "count") {
            if (static_cast<int>(atom_getfloat(&argv[0])) == count()) return;
        } else if (m == "output") {
            const int idx = gramsci::choiceIndex(argc, argv, {"polar", "xyz"}, static_cast<int>(out_mode));
            t_atom a;
            SETFLOAT(&a, static_cast<t_float>(idx));
            handle("output", 1, &a, false);
            return;
        } else if (m == "view") {
            const int idx = gramsci::choiceIndex(argc, argv, {"3d", "top", "front", "side"}, static_cast<int>(cam.preset));
            t_atom a;
            SETSYMBOL(&a, gensym(kViews[idx]));
            handle("view", 1, &a, false);
            return;
        } else if (m == "extent") {
            if (atom_getfloat(&argv[0]) <= 0.0f) {
                t_atom a;
                SETSYMBOL(&a, gensym("auto"));
                handle("extent", 1, &a, false);
                return;
            }
        } else if (m == "mass" || m == "radius") {
            handle(m, 1, argv, false);            // the default for new bodies
            return;
        }
        handle(m, argc, argv, false);
    }

    static void loadbangMethod(GrSpatPhys* self, t_floatarg action) {
        if (static_cast<int>(action) != 0) return;
        gramsci::StateLock lk(self->stateMutex());
        self->onBang(0);
    }
};

extern "C" void setup_gr0x2espat0x2ephys(void) {
    GrSpatPhys::registerClass("gr.spat.phys");
    class_addmethod(GrSpatPhys::pdClass(), reinterpret_cast<t_method>(&GrSpatPhys::loadbangMethod),
                    gensym("loadbang"), A_DEFFLOAT, 0);
}
