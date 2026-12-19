/**
 * @file amb_rot_tilde.cpp
 * @brief gr.spat.amb.rot~ (alias gr.amb.rot~) - rotation and mirroring of an Ambisonics sound field (ACN, orders 0..8)
 *
 * One multichannel Ambisonics inlet and outlet of the same width, and a control outlet for info. The sound field
 * is turned by yaw (about the vertical axis, positive counterclockwise seen from above: a source at azimuth 0
 * goes to azimuth +yaw), pitch (positive raises the front) and roll (positive raises the left), applied in the
 * order roll, pitch, yaw. Mirroring (front/back, left/right, up/down) comes before the rotation. The rotation
 * matrix of the harmonics is recomputed each block while something moves and faded over the block, so there are
 * no clicks; every move takes an optional time in ms (@ramp is the default). Normalization does not matter:
 * the matrix is block diagonal by degree.
 *
 * Interface: a compact 26 px header bar showing yaw, pitch, roll, flip axes and inv, with an expand toggle.
 * Expanded, it shows a 3D wireframe sphere rotated and mirrored in real time with the three axes (front, left, up);
 * drag to adjust yaw/pitch, Shift+drag for roll, double-click to reset.
 *
 * Attributes: @yaw @pitch @roll @flip <x y z> @spin <deg/s> @ramp <ms> @inv @expanded @width @height @guifps
 *             @theme @keep @presetname.
 */

#include "gramsci.hpp"
#include "gr_amb.h"
#include "gr_amb_xform.h"
#include "gr_ordbadge.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

namespace amb = gramsci::amb;
namespace ob = gramsci::ordbadge;

const char* const kObj = "gr.amb.rot~";

}  // namespace

class GrAmbRot : public gramsci::Object<GrAmbRot> {
public:
    static constexpr float kCompactH = 17.0f;
    static constexpr float kHeaderH = 17.0f;
    static constexpr float kMinExpanded = 110.0f;
    static constexpr float kMinWidth = 220.0f;

    // control & DSP parameters
    amb::Fit fit;
    amb::Mixer mixer;
    amb::Ramp yaw, pitch, roll;
    amb::Ramp flip[3];              // 0 = as is, 1 = mirrored; x: front/back, y: left/right, z: up/down
    double spin = 0.0;              // deg/s added to the yaw
    double spin_phase = 0.0;
    double ramp_ms = 30.0;
    bool inverse = false;

    double sr = 48000.0;
    int block = 0, nin = 0, order = 0, nmix = 1;
    // the order of the bus: (order + 1)^2 channels in and out; -1 = follow the input
    static constexpr int kDefOrd = 3;
    int ord = kDefOrd, ord_args = kDefOrd;
    int nsig = 0;                   // channels arriving at the inlet
    int warned_sig = -1;
    ob::Menu menu;
    bool menu_opened = false;       // the menu expanded the object (it folds back when the menu closes)
    bool ready = false, dirty = true, fresh = true;
    const t_sample* in = nullptr;
    t_sample* out = nullptr;
    std::vector<float> scratch, matrix;

    // display state published from DSP (or control when DSP is idle)
    std::atomic<float> disp_yaw{0.0f}, disp_pitch{0.0f}, disp_roll{0.0f};
    std::atomic<float> disp_flip[3] = {{0.0f}, {0.0f}, {0.0f}};
    std::atomic<int> disp_order{-1};
    float last_yaw = 0.0f, last_pitch = 0.0f, last_roll = 0.0f;
    float last_flip[3] = {0.0f, 0.0f, 0.0f};
    int last_order = -1;

    // UI state
    bool expanded = false;
    float expanded_height = 186.0f;
    int expected_w = 0, expected_h = 0;
    bool dark = true;
    gramsci::Color c_bg, c_header, c_border, c_grid, c_text, c_dim, c_accent, c_graph, c_ok, c_warn, c_sel;
    t_clock* gui_clock = nullptr;

    enum DragKind { DragNone = 0, DragYaw, DragPitch, DragRoll, DragSphere };
    int drag_kind = DragNone;
    float drag_x0 = 0.0f, drag_y0 = 0.0f;
    double drag_v0 = 0.0, drag_v1 = 0.0;

    ~GrAmbRot() {
        stopRenderWorker();
        if (gui_clock) clock_free(gui_clock);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;
        c_header = t.surface;
        c_border = t.border;
        c_grid = t.grid;
        c_text = t.text;
        c_dim = t.textDim;
        c_accent = t.accent;
        c_graph = t.graph;
        c_ok = t.vu;
        c_warn = t.rec;
        c_sel = t.led;
    }

    // ---------------------------------------------------------------- setup
    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? sys_getsr() : 48000.0;
        amb::tables();

        yaw.set(p.getPositionalFloat(0, p.getFloat("yaw azimuth", 0.0f)));
        pitch.set(p.getPositionalFloat(1, p.getFloat("pitch tilt", 0.0f)));
        roll.set(p.getPositionalFloat(2, p.getFloat("roll tumble", 0.0f)));
        spin = p.getFloat("spin", 0.0f);
        ramp_ms = std::max(0.0f, p.getFloat("ramp", 30.0f));
        inverse = p.getBool("inv inverse", false);

        const auto fv = p.getValues("flip mirror");
        if (fv.size() >= 3 && !fv[0].is_symbol && !fv[1].is_symbol && !fv[2].is_symbol) {
            for (int a = 0; a < 3; ++a) flip[a].set(fv[static_cast<size_t>(a)].f != 0.0f ? 1.0 : 0.0);
        } else if (!fv.empty() && fv[0].is_symbol) {
            const int a = axisIndex(fv[0].s);
            if (a >= 0) {
                const bool on = fv.size() < 2 || fv[1].f != 0.0f;
                flip[a].set(on ? 1.0 : 0.0);
            }
        }
        for (auto* r : {&yaw, &pitch, &roll}) r->set(r->target);
        for (auto& f : flip) f.set(f.target);

        ord = p.getString("ord order") == "auto" ? -1
                                                 : std::clamp(static_cast<int>(p.getFloat("ord order", static_cast<float>(kDefOrd))), 0, amb::kMaxOrder);
        ord_args = ord;
        expanded = p.getBool("expanded expand", false);
        const float w = std::max(kMinWidth, p.getFloat("width w", 384.0f));
        const float h = p.getFloat("height h", 186.0f);
        if (h >= kMinExpanded) expanded_height = h;
        setGuiFps(std::clamp(p.getFloat("guifps fps", 20.0f), 1.0f, 120.0f));

        useTheme(p);
        createDspOutlets(1, 1);
        hdr.inlets = 1;
        setResizable(true, static_cast<int>(kMinWidth), static_cast<int>(kCompactH), false);
        sizeTo(w, expanded ? expanded_height : kCompactH);

        syncDisplayAtomics(0);
        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrAmbRot::onGuiTick));
        clock_delay(gui_clock, 1000.0 / static_cast<double>(guiFps()));
    }

    // ---------------------------------------------------------------- matrix & DSP
    void buildMatrix(long ahead) {
        const double y = yaw.at(ahead) + spin_phase + spin * static_cast<double>(ahead) / sr;
        amb::Mat3 R = amb::rotationMatrix(y, pitch.at(ahead), roll.at(ahead));
        if (inverse) R = amb::transpose(R);
        fit.build([&R](const amb::Vec3& e, amb::Vec3& o, double&) { o = amb::apply(R, e); }, true, matrix);
        const int n = fit.n;
        float sign[3];
        for (int a = 0; a < 3; ++a) sign[a] = static_cast<float>(1.0 - 2.0 * flip[a].at(ahead));
        for (int j = 0; j < n; ++j) {
            float s = 1.0f;
            for (int a = 0; a < 3; ++a)
                if (amb::mirrorParity(j, a)) s *= sign[a];
            if (s == 1.0f) continue;
            for (int i = 0; i < n; ++i) matrix[static_cast<size_t>(i) * n + j] *= s;
        }
    }

    bool moving() const {
        return dirty || yaw.active() || pitch.active() || roll.active() || spin != 0.0 ||
               flip[0].active() || flip[1].active() || flip[2].active();
    }

    void syncDisplayAtomics(long ahead) {
        disp_yaw.store(static_cast<float>(yaw.at(ahead) + spin_phase), std::memory_order_relaxed);
        disp_pitch.store(static_cast<float>(pitch.at(ahead)), std::memory_order_relaxed);
        disp_roll.store(static_cast<float>(roll.at(ahead)), std::memory_order_relaxed);
        for (int a = 0; a < 3; ++a)
            disp_flip[a].store(static_cast<float>(flip[a].at(ahead)), std::memory_order_relaxed);
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
        block = sp[0]->s_n;
        nsig = std::max(1, static_cast<int>(sp[0]->s_nchans));
        nin = ord >= 0 ? amb::channelsForOrder(ord) : nsig;
        order = std::min(amb::orderFromChannels(nin), amb::kMaxOrder);
        nmix = amb::channelsForOrder(order);
        ready = fit.init(order);
        mixer.setup(order, true);
        in = sp[0]->s_vec;
        signal_setmultiout(&sp[1], nin);
        out = sp[1]->s_vec;
        scratch.assign(static_cast<size_t>(nin) * block, 0.0f);
        dirty = fresh = true;
        disp_order.store(order, std::memory_order_relaxed);
        repaint(gramsci::LAYER_ALL);
        dsp_add(&GrAmbRot::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrAmbRot*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const int n = block;
        if (!ready || n <= 0) {
            if (out && n > 0) std::memset(out, 0, static_cast<size_t>(nin) * n * sizeof(t_sample));
            return;
        }
        if (moving()) {
            buildMatrix(n);
            mixer.retarget(matrix, fresh ? 0 : n);
            fresh = dirty = false;
        }
        // a fixed order: extra input channels are dropped, missing ones stay silent
        std::memcpy(scratch.data(), in, static_cast<size_t>(std::min(nin, nsig)) * n * sizeof(t_sample));
        mixer.process(scratch.data(), out, n);
        if (nin > nmix)
            std::memcpy(out + static_cast<size_t>(nmix) * n, scratch.data() + static_cast<size_t>(nmix) * n,
                        static_cast<size_t>(nin - nmix) * n * sizeof(t_sample));
        yaw.advance(n);
        pitch.advance(n);
        roll.advance(n);
        for (auto& f : flip) f.advance(n);
        spin_phase = std::fmod(spin_phase + spin * n / sr, 360.0);
        syncDisplayAtomics(0);
    }

    // ---------------------------------------------------------------- size & timer
    void sizeTo(float w, float h) {
        setSize(w, h);
        expected_w = width();
        expected_h = height();
    }

    void setExpanded(bool on) {
        expanded = on;
        sizeTo(static_cast<float>(width()), expanded ? expanded_height : kCompactH);
        repaint(gramsci::LAYER_ALL);
    }

    void onResized(int w, int h) {
        if (w == expected_w && h == expected_h) return;
        expected_w = w;
        expected_h = h;
        expanded = h > static_cast<int>(kCompactH) + 10;
        if (expanded) {
            expanded_height = std::max(static_cast<float>(h), kMinExpanded);
            if (expanded_height > static_cast<float>(h)) sizeTo(static_cast<float>(w), expanded_height);
        }
        repaint(gramsci::LAYER_ALL);
    }

    static void onGuiTick(GrAmbRot* self) {
        gramsci::StateLock lk(self->stateMutex());
        // (one channel is also what an inlet with nothing connected gets: the badge shows it, the console does not)
        if (self->mismatch() && self->nsig > 1 && self->warned_sig != self->nsig) {
            self->warned_sig = self->nsig;
            const int io = ob::orderOf(self->nsig);
            char hint[96] = "";
            if (io >= 0) std::snprintf(hint, sizeof hint, " (the input is order %d: ord %d, or ord auto)", io, io);
            pd_error(&self->hdr.pd, "[%s] the input has %d channels but order %d takes %d: %s%s", kObj, self->nsig,
                     self->ord, self->nin, self->nsig > self->nin ? "the extra channels are dropped" : "the missing channels are silent", hint);
        } else if (!self->mismatch()) {
            self->warned_sig = -1;
        }
        const float y = self->disp_yaw.load(std::memory_order_relaxed);
        const float p = self->disp_pitch.load(std::memory_order_relaxed);
        const float r = self->disp_roll.load(std::memory_order_relaxed);
        const float f0 = self->disp_flip[0].load(std::memory_order_relaxed);
        const float f1 = self->disp_flip[1].load(std::memory_order_relaxed);
        const float f2 = self->disp_flip[2].load(std::memory_order_relaxed);
        const int ord = self->disp_order.load(std::memory_order_relaxed);
        if (std::fabs(y - self->last_yaw) > 0.05f || std::fabs(p - self->last_pitch) > 0.05f ||
            std::fabs(r - self->last_roll) > 0.05f || std::fabs(f0 - self->last_flip[0]) > 0.005f ||
            std::fabs(f1 - self->last_flip[1]) > 0.005f || std::fabs(f2 - self->last_flip[2]) > 0.005f ||
            ord != self->last_order) {
            self->last_yaw = y;
            self->last_pitch = p;
            self->last_roll = r;
            self->last_flip[0] = f0;
            self->last_flip[1] = f1;
            self->last_flip[2] = f2;
            self->last_order = ord;
            self->repaint(gramsci::LAYER_MAIN);
        }
        clock_delay(self->gui_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }

    // ---------------------------------------------------------------- messages
    int ctrlOutlet() const { return hdr.sigoutlets; }

    void outputInfo() {
        t_atom a[3];
        SETFLOAT(&a[0], static_cast<t_float>(yaw.target));
        SETFLOAT(&a[1], static_cast<t_float>(pitch.target));
        SETFLOAT(&a[2], static_cast<t_float>(roll.target));
        outletAnything(ctrlOutlet(), gensym("rot"), 3, a);
        for (int i = 0; i < 3; ++i) SETFLOAT(&a[i], static_cast<t_float>(flip[i].target));
        outletAnything(ctrlOutlet(), gensym("flip"), 3, a);
        SETFLOAT(&a[0], static_cast<t_float>(spin));
        outletAnything(ctrlOutlet(), gensym("spin"), 1, a);
        SETFLOAT(&a[0], static_cast<t_float>(order));
        outletAnything(ctrlOutlet(), gensym("order"), 1, a);
    }

    static int axisIndex(const std::string& s) {
        if (s == "x" || s == "front" || s == "back" || s == "fb") return 0;
        if (s == "y" || s == "left" || s == "right" || s == "lr") return 1;
        if (s == "z" || s == "up" || s == "down" || s == "ud") return 2;
        return -1;
    }

    void onBang(int) { outputInfo(); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string m = s ? s->s_name : "";
        if (!handle(m, argc, argv)) pd_error(&hdr.pd, "%s: no method for \"%s\"", kObj, m.c_str());
    }

    bool handle(const std::string& m, int argc, const t_atom* argv) {
        if (m == "ord" || m == "order") {
            if (argc > 0 && amb::atomText(argv[0]) == "auto") setOrder(-1);
            else if (amb::isNum(argc, argv, 0)) setOrder(std::clamp(static_cast<int>(amb::num(argv, 0)), 0, amb::kMaxOrder));
            else pd_error(&hdr.pd, "[%s] ord <auto|0..8>", kObj);
            return true;
        }
        if (m == "ordindex") {                      // properties: 0 = auto, then the orders
            setOrder(std::clamp(static_cast<int>(amb::isNum(argc, argv, 0) ? amb::num(argv, 0) : 0.0f), 0, amb::kMaxOrder + 1) - 1);
            return true;
        }
        const double def_ms = restoringState() ? 0.0 : ramp_ms;
        auto ms = [&](int i) { return amb::isNum(argc, argv, i) ? std::max(0.0, static_cast<double>(amb::num(argv, i))) : def_ms; };
        auto finite = [](double v) { return std::isfinite(v); };
        auto fnum = [&](float d) { return amb::isNum(argc, argv, 0) ? amb::num(argv, 0) : d; };

        if (m == "yaw" || m == "azimuth" || m == "pitch" || m == "tilt" || m == "roll" || m == "tumble") {
            if (!amb::isNum(argc, argv, 0) || !finite(amb::num(argv, 0))) {
                pd_error(&hdr.pd, "%s: usage: %s <deg> [ms]", kObj, m.c_str());
                return true;
            }
            amb::Ramp& r = (m == "yaw" || m == "azimuth") ? yaw : ((m == "pitch" || m == "tilt") ? pitch : roll);
            r.to(amb::num(argv, 0), ms(1), sr);
        } else if (m == "rot" || m == "rotate") {
            if (argc < 3 || !amb::isNum(argc, argv, 0) || !amb::isNum(argc, argv, 1) || !amb::isNum(argc, argv, 2)) {
                pd_error(&hdr.pd, "%s: usage: rot <yaw> <pitch> <roll> [ms]", kObj);
                return true;
            }
            const double t = ms(3);
            yaw.to(amb::num(argv, 0), t, sr);
            pitch.to(amb::num(argv, 1), t, sr);
            roll.to(amb::num(argv, 2), t, sr);
        } else if (m == "spin") {
            if (amb::isNum(argc, argv, 0) && finite(amb::num(argv, 0))) spin = amb::num(argv, 0);
            else pd_error(&hdr.pd, "%s: usage: spin <deg/s>", kObj);
        } else if (m == "flip" || m == "mirror") {
            if (argc >= 3 && amb::isNum(argc, argv, 0) && amb::isNum(argc, argv, 1) && amb::isNum(argc, argv, 2)) {
                const double t = ms(3);
                for (int a = 0; a < 3; ++a) flip[a].to(amb::num(argv, a) != 0.0f ? 1.0 : 0.0, t, sr);
            } else if (argc >= 1 && argv[0].a_type == A_SYMBOL && axisIndex(amb::atomText(argv[0])) >= 0) {
                const int a = axisIndex(amb::atomText(argv[0]));
                const bool on = !amb::isNum(argc, argv, 1) || amb::num(argv, 1) != 0.0f;
                flip[a].to(on ? 1.0 : 0.0, ms(2), sr);
            } else {
                pd_error(&hdr.pd, "%s: usage: flip <x|y|z|front|left|up> [0|1] [ms]  or  flip <x> <y> <z> [ms]", kObj);
            }
        } else if (m == "flipx" || m == "flipy" || m == "flipz") {
            const int a = m == "flipx" ? 0 : (m == "flipy" ? 1 : 2);
            flip[a].to(fnum(1.0f) != 0.0f ? 1.0 : 0.0, def_ms, sr);
        } else if (m == "inv" || m == "inverse") {
            inverse = argc == 0 || amb::num(argv, 0) != 0.0f;
        } else if (m == "ramp") {
            if (amb::isNum(argc, argv, 0)) ramp_ms = std::max(0.0f, amb::num(argv, 0));
            else pd_error(&hdr.pd, "%s: usage: ramp <ms>", kObj);
        } else if (m == "reset") {
            const double t = ms(0);
            yaw.to(0, t, sr);
            pitch.to(0, t, sr);
            roll.to(0, t, sr);
            for (auto& f : flip) f.to(0, t, sr);
            spin = 0.0;
            spin_phase = 0.0;
        } else if (m == "info") {
            outputInfo();
            return true;
        } else if (m == "expand") {
            setExpanded(argc == 0 || fnum(1.0f) != 0.0f);
            return true;
        } else if (m == "collapse") {
            setExpanded(false);
            return true;
        } else if (m == "expanded") {
            setExpanded(fnum(1.0f) != 0.0f);
            return true;
        } else if (m == "expandheight") {
            expanded_height = std::clamp(fnum(186.0f), kMinExpanded, 800.0f);
            if (expanded) setExpanded(true);
            return true;
        } else if (m == "guifps" || m == "fps") {
            if (amb::isNum(argc, argv, 0) && amb::num(argv, 0) > 0.0f) setGuiFps(std::clamp(amb::num(argv, 0), 1.0f, 120.0f));
            return true;
        } else if (m == "dark") {
            dark = fnum(1.0f) != 0.0f;
            clearThemeName();
        } else {
            return false;
        }
        dirty = true;
        if (!ready) {
            for (auto* r : {&yaw, &pitch, &roll}) r->set(r->target);
            for (auto& f : flip) f.set(f.target);
        }
        syncDisplayAtomics(0);
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    // ---------------------------------------------------------------- properties & presets
    void declareProperties(PropertyBuilder& b) {
        b.section("Rotation");
        b.addFloat("Yaw (deg)", "yaw", static_cast<float>(yaw.target), -360.0f, 360.0f);
        b.addFloat("Pitch (deg)", "pitch", static_cast<float>(pitch.target), -180.0f, 180.0f);
        b.addFloat("Roll (deg)", "roll", static_cast<float>(roll.target), -180.0f, 180.0f);
        b.addFloat("Spin (deg/s)", "spin", static_cast<float>(spin), -720.0f, 720.0f);
        b.addBool("Inverse (head tracking)", "inv", inverse);
        b.addFloat("Ramp (ms)", "ramp", static_cast<float>(ramp_ms), 0.0f, 10000.0f);

        b.section("Mirror");
        b.addBool("Flip front/back (X)", "flipx", flip[0].target >= 0.5);
        b.addBool("Flip left/right (Y)", "flipy", flip[1].target >= 0.5);
        b.addBool("Flip up/down (Z)", "flipz", flip[2].target >= 0.5);

        b.section("Channels");
        b.addCombo("Ambisonics order", "ordindex", ord + 1, {"auto (follow input)", "0", "1", "2", "3", "4", "5", "6", "7", "8"});

        b.section("View");
        b.addBool("Expanded", "expanded", expanded);
        b.addInt("Expanded height", "expandheight", static_cast<int>(expanded_height), static_cast<int>(kMinExpanded), 800);
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        handle(method, argc, argv);
    }

    void savePreset(StateWriter& w) {
        w.msg("ramp", {static_cast<float>(ramp_ms)});
        w.msg("inv", {inverse ? 1.0f : 0.0f});
        w.msg("spin", {static_cast<float>(spin)});
        w.msg("rot", {static_cast<float>(yaw.target), static_cast<float>(pitch.target), static_cast<float>(roll.target), 0.0f});
        w.msg("flip", {static_cast<float>(flip[0].target), static_cast<float>(flip[1].target), static_cast<float>(flip[2].target), 0.0f});
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { handle(s ? s : "", argc, argv); }

    // the order decides the channels: a change made after creation always goes with the patch
    void saveLayout(StateWriter& w) {
        if (ord != ord_args) w.msg("ord", ord < 0 ? Atoms().s("auto") : Atoms{static_cast<float>(ord)});
    }
    bool savesProperty(const std::string& m) const { return m != "ordindex"; }

    // ---------------------------------------------------------------- order
    bool mismatch() const { return nsig > 0 && ord >= 0 && nsig != nin; }
    std::string badgeText() const { return ob::text(ord, false, nsig, nin); }
    ob::Colors badgeColors() const { return {c_header, c_bg, c_border, c_text, c_sel, c_warn}; }

    void setOrder(int o) {
        if (o == ord) return;
        ord = o;
        if (nsig > 0) canvas_update_dsp();
        repaint(gramsci::LAYER_ALL);
        if (restoringState()) return;
        t_atom a;
        if (ord < 0) SETSYMBOL(&a, gensym("auto"));
        else SETFLOAT(&a, static_cast<float>(ord));
        outletAnything(ctrlOutlet(), gensym("ord"), 1, &a);
    }

    // header: the name of the object, the order badge, then the values; the name goes first when it does not fit
    float headerHeight() const { return expanded ? kHeaderH : static_cast<float>(height()); }
    float badgeWidth() const { return textWidth(badgeText(), ob::kFont) + 20.0f; }
    bool nameFits(float W) const { return W >= 32.0f + textWidth(kObj, 9.0f) + badgeWidth() + 195.0f; }
    ob::Box badgeAt(float W) const {
        ob::Box b = ob::badgeBox(*this, 0.0f, headerHeight(), badgeText());
        b.x = nameFits(W) ? 16.0f + textWidth(kObj, 9.0f) : 8.0f;
        return b;
    }
    bool flagsFit(float W) const { return W >= cellsStart(W) + 105.0f + 66.0f + 22.0f; }
    float cellsStart(float W) const {
        const ob::Box b = badgeAt(W);
        return b.x + b.w + 8.0f;
    }

    void openMenu(bool open) {
        menu = {};
        menu.open = open;
        if (open && !expanded) {
            menu_opened = true;
            setExpanded(true);
        } else if (!open && menu_opened) {
            menu_opened = false;
            setExpanded(false);
        }
        repaint(gramsci::LAYER_ALL);
    }

    // a click while the menu is open: a choice, or closing it
    void pressMenu(float x, float y) {
        const int code = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), kHeaderH, false, x, y);
        openMenu(false);
        if (code == ob::kNone) return;
        setOrder(code == ob::kAuto ? -1 : code);
        if (hdr.canvas) canvas_dirty(hdr.canvas, 1);
    }

    void mouseMoved(float x, float y, int) {
        if (!menu.open) return;
        const int c = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), kHeaderH, false, x, y);
        if (c != menu.hover) {
            menu.hover = c;
            repaint(gramsci::LAYER_MAIN);
        }
    }
    void presetOutput() { outputInfo(); }

    // ---------------------------------------------------------------- drawing
    struct Cell { float x, w; };

    void headerLayout(float W, Cell& cy, Cell& cp, Cell& cr, Cell& fx, Cell& fy, Cell& fz, Cell& invb) const {
        const float right = W - 22.0f;
        const bool showFlags = flagsFit(W);
        const float flagsW = showFlags ? 66.0f : 0.0f;
        const float start = cellsStart(W);
        const float avail = std::max(90.0f, right - start - flagsW - 4.0f);
        const float cw = avail / 3.0f;
        cy = {start, cw - 2.0f};
        cp = {start + cw, cw - 2.0f};
        cr = {start + 2.0f * cw, cw - 2.0f};
        const float fx0 = right - flagsW;
        fx = {fx0, 14.0f};
        fy = {fx0 + 15.0f, 14.0f};
        fz = {fx0 + 30.0f, 14.0f};
        invb = {fx0 + 46.0f, 20.0f};
    }

    static std::string degShort(const char* prefix, float v) {
        char b[24];
        const float r = std::round(v);
        std::snprintf(b, sizeof b, "%s%.0f", prefix, static_cast<double>(r == 0.0f ? 0.0f : r));
        return b;
    }

    void drawArrow(gramsci::Graphics& g, float W, float H) const {
        const float ax = W - 12.0f, ay = H * 0.5f;
        const float d = expanded ? 2.0f : -2.0f;
        gramsci::Path p(ax - 3.5f, ay + d);
        p.lineTo(ax, ay - d);
        p.lineTo(ax + 3.5f, ay + d);
        g.setColor(c_dim);
        g.strokePath(p, 1.4f);
    }

    static void projectAmb(float ax, float ay, float az, float cx, float cy, float R, float& sx, float& sy, float& zeye) {
        // Ambisonics (ax front, ay left, az up) -> world (wx = -ay right, wy = ax front, wz = az up)
        const float wx = -ay, wy = ax, wz = az;
        constexpr float kCamY = -24.0f * 0.0174532925f;
        constexpr float kCamP = 24.0f * 0.0174532925f;
        const float cyy = std::cos(kCamY), syy = std::sin(kCamY);
        const float ccp = std::cos(kCamP), ssp = std::sin(kCamP);
        // right = (cyy, syy, 0); eye = (syy*ccp, -cyy*ccp, ssp); up = cross(eye, right)
        const float rx = cyy, ry = syy, rz = 0.0f;
        const float ex = syy * ccp, ey = -cyy * ccp, ez = ssp;
        const float ux = ey * rz - ez * ry;
        const float uy = ez * rx - ex * rz;
        const float uz = ex * ry - ey * rx;
        const float u = wx * rx + wy * ry + wz * rz;
        const float v = wx * ux + wy * uy + wz * uz;
        zeye = wx * ex + wy * ey + wz * ez;
        sx = cx + u * R;
        sy = cy - v * R;
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float hh = expanded ? kHeaderH : H;

        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 6.0f);
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, hh - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, hh, W - 1.0f, hh, 1.0f);
        }

        const float yv = disp_yaw.load(std::memory_order_relaxed);
        const float pv = disp_pitch.load(std::memory_order_relaxed);
        const float rv = disp_roll.load(std::memory_order_relaxed);
        const float f0 = disp_flip[0].load(std::memory_order_relaxed);
        const float f1 = disp_flip[1].load(std::memory_order_relaxed);
        const float f2 = disp_flip[2].load(std::memory_order_relaxed);

        const float cy = hh * 0.5f;
        if (nameFits(W)) drawObjectName(g, kObj, 8.0f, cy, 8.5f, c_text, c_header);
        ob::drawBadge(*this, g, badgeAt(W), badgeText(), mismatch(), menu.open, badgeColors());

        Cell cY, cP, cR, fx, fy, fz, invb;
        headerLayout(W, cY, cP, cR, fx, fy, fz, invb);

        auto drawVal = [&](const Cell& c, const char* lbl, float val) {
            const bool nz = std::fabs(val) > 0.25f;
            g.setColor(nz ? c_sel : c_text);
            drawTextCY(g, degShort(lbl, val), c.x, cy, c.w, 10.0f);
        };
        drawVal(cY, "Y", yv);
        drawVal(cP, "P", pv);
        drawVal(cR, "R", rv);

        if (flagsFit(W)) {
            auto drawPill = [&](const Cell& c, const char* txt, bool on, const gramsci::Color& col) {
                g.setColor(on ? col.withAlpha(0.24f) : c_bg.withAlpha(0.55f));
                g.fillRoundedRect(c.x, cy - 7.5f, c.w, 15.0f, 3.0f);
                g.setColor(on ? col : c_dim);
                drawTextCY(g, txt, c.x + 2.0f, cy, c.w - 2.0f, 8.5f);
            };
            drawPill(fx, "X", f0 >= 0.5f, c_warn);
            drawPill(fy, "Y", f1 >= 0.5f, c_warn);
            drawPill(fz, "Z", f2 >= 0.5f, c_warn);
            drawPill(invb, "inv", inverse, c_accent);
        }
        drawArrow(g, W, hh);

        if (expanded) {
            g.setColor(c_border);
            g.drawLine(0.0f, hh, W, hh, 1.0f);

            const float bodyH = H - hh;
            const float cx = W * 0.5f;
            const float cy3 = hh + bodyH * 0.5f;
            const float R = std::max(24.0f, std::min(W - 28.0f, bodyH - 22.0f) * 0.44f);

            // outer sphere outline + fixed reference equator
            g.setColor(c_border.withAlpha(0.75f));
            g.strokeEllipse(cx - R, cy3 - R, 2.0f * R, 2.0f * R, 1.0f);

            constexpr int kSegs = 48;
            const float kTwoPi = 6.28318530718f;
            g.setColor(c_grid.withAlpha(0.45f));
            for (int i = 0; i < kSegs; ++i) {
                const float a0 = kTwoPi * i / kSegs, a1 = kTwoPi * (i + 1) / kSegs;
                float x0, y0, z0, x1, y1, z1;
                projectAmb(std::cos(a0), std::sin(a0), 0.0f, cx, cy3, R, x0, y0, z0);
                projectAmb(std::cos(a1), std::sin(a1), 0.0f, cx, cy3, R, x1, y1, z1);
                g.drawLine(x0, y0, x1, y1, 0.8f);
            }
            // fixed front tick
            {
                float x0, y0, z0;
                projectAmb(1.06f, 0.0f, 0.0f, cx, cy3, R, x0, y0, z0);
                g.setColor(c_dim.withAlpha(0.6f));
                g.fillEllipse(x0 - 2.0f, y0 - 2.0f, 4.0f, 4.0f);
            }

            // transformation matrix: M * v = R(yaw, pitch, roll) * flip * v (or R^T for inv)
            amb::Mat3 Rm = amb::rotationMatrix(yv, pv, rv);
            if (inverse) Rm = amb::transpose(Rm);
            const double sx = 1.0 - 2.0 * f0, sy = 1.0 - 2.0 * f1, sz = 1.0 - 2.0 * f2;
            auto xform = [&](float ex, float ey, float ez, float& sxo, float& syo, float& ze) {
                const amb::Vec3 v = amb::apply(Rm, {sx * ex, sy * ey, sz * ez});
                projectAmb(static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]), cx, cy3, R, sxo, syo, ze);
            };

            auto drawCircle = [&](int plane, const gramsci::Color& col, float lw) {
                for (int i = 0; i < kSegs; ++i) {
                    const float a0 = kTwoPi * i / kSegs, a1 = kTwoPi * (i + 1) / kSegs;
                    auto pt = [&](float a, float& px, float& py, float& pz) {
                        if (plane == 0) xform(std::cos(a), std::sin(a), 0.0f, px, py, pz);
                        else if (plane == 1) xform(std::cos(a), 0.0f, std::sin(a), px, py, pz);
                        else xform(0.0f, std::cos(a), std::sin(a), px, py, pz);
                    };
                    float x0, y0, z0, x1, y1, z1;
                    pt(a0, x0, y0, z0);
                    pt(a1, x1, y1, z1);
                    const bool front = (z0 + z1) >= 0.0f;
                    g.setColor(col.withAlpha(front ? 0.85f : 0.25f));
                    g.drawLine(x0, y0, x1, y1, front ? lw : lw * 0.7f);
                }
            };
            drawCircle(1, c_dim, 1.0f);     // XZ meridian
            drawCircle(2, c_dim, 1.0f);     // YZ meridian
            drawCircle(0, c_graph, 1.3f);   // equator

            // transformed axes: +X front, +Y left, +Z up
            auto drawAxis = [&](float ex, float ey, float ez, const char* lbl, bool flipped, const gramsci::Color& col) {
                float px, py, pz;
                xform(ex, ey, ez, px, py, pz);
                const float alpha = pz >= 0.0f ? 0.95f : 0.45f;
                g.setColor(col.withAlpha(alpha));
                g.drawLine(cx, cy3, px, py, 1.8f);
                const float rdot = (ex > 0.5f) ? 4.2f : 3.2f;
                g.fillEllipse(px - rdot, py - rdot, 2.0f * rdot, 2.0f * rdot);
                std::string text = flipped ? std::string("-") + lbl : std::string(lbl);
                g.setColor(col.withAlpha(std::max(alpha, 0.7f)));
                g.drawText(text, px + 5.0f, py - 6.0f, 22.0f, 9.0f);
            };
            drawAxis(0.0f, 0.0f, 1.0f, "U", f2 >= 0.5f, c_graph);
            drawAxis(0.0f, 1.0f, 0.0f, "L", f1 >= 0.5f, c_ok);
            drawAxis(1.0f, 0.0f, 0.0f, "F", f0 >= 0.5f, c_accent);

            // corner readouts
            char info[64];
            const int ord = disp_order.load(std::memory_order_relaxed);
            if (ord >= 0 && std::fabs(spin) > 0.01) std::snprintf(info, sizeof info, "O%d  spin %.0f/s", ord, spin);
            else if (ord >= 0) std::snprintf(info, sizeof info, "O%d", ord);
            else if (std::fabs(spin) > 0.01) std::snprintf(info, sizeof info, "spin %.0f/s", spin);
            else info[0] = '\0';
            if (info[0]) {
                g.setColor(c_dim);
                g.drawText(info, 8.0f, H - 15.0f, W * 0.6f, 9.0f);
            }
            if (inverse) {
                g.setColor(c_accent);
                g.drawText("inv", W - 26.0f, H - 15.0f, 22.0f, 9.0f);
            }
        }

        if (menu.open) ob::drawMenu(*this, g, W, H, kHeaderH, ob::selectedCode(ord, false), menu.hover, false, badgeColors());
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    // ---------------------------------------------------------------- mouse
    static bool hitCell(const Cell& c, float x) { return x >= c.x && x < c.x + c.w; }

    void mousePressed(float x, float y, int, int mods) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float hh = expanded ? kHeaderH : H;
        const bool dbl = (mods & 4) != 0;

        drag_kind = DragNone;
        if (menu.open) {
            pressMenu(x, y);
            return;
        }
        if (y < hh && badgeAt(W).contains(x, y)) {
            openMenu(true);
            return;
        }
        if (y < hh) {
            if (x >= W - 22.0f) {
                setExpanded(!expanded);
                return;
            }
            Cell cY, cP, cR, fx, fy, fz, invb;
            headerLayout(W, cY, cP, cR, fx, fy, fz, invb);
            if (flagsFit(W)) {
                if (hitCell(fx, x) || hitCell(fy, x) || hitCell(fz, x)) {
                    const int a = hitCell(fx, x) ? 0 : (hitCell(fy, x) ? 1 : 2);
                    beginEdit();
                    flip[a].to(flip[a].target >= 0.5 ? 0.0 : 1.0, ramp_ms, sr);
                    dirty = true;
                    syncDisplayAtomics(0);
                    repaint(gramsci::LAYER_ALL);
                    return;
                }
                if (hitCell(invb, x)) {
                    beginEdit();
                    inverse = !inverse;
                    dirty = true;
                    repaint(gramsci::LAYER_ALL);
                    return;
                }
            }
            if (hitCell(cY, x) || hitCell(cP, x) || hitCell(cR, x)) {
                const int k = hitCell(cY, x) ? DragYaw : (hitCell(cP, x) ? DragPitch : DragRoll);
                amb::Ramp& r = (k == DragYaw) ? yaw : ((k == DragPitch) ? pitch : roll);
                if (dbl) {
                    beginEdit();
                    r.to(0.0, ramp_ms, sr);
                    dirty = true;
                    syncDisplayAtomics(0);
                    repaint(gramsci::LAYER_ALL);
                    return;
                }
                drag_kind = k;
                drag_x0 = x;
                drag_y0 = y;
                drag_v0 = r.target;
                return;
            }
            if (!expanded) setExpanded(true);
            return;
        }

        if (dbl) {
            beginEdit();
            yaw.to(0.0, ramp_ms, sr);
            pitch.to(0.0, ramp_ms, sr);
            roll.to(0.0, ramp_ms, sr);
            dirty = true;
            syncDisplayAtomics(0);
            repaint(gramsci::LAYER_ALL);
            return;
        }
        drag_kind = DragSphere;
        drag_x0 = x;
        drag_y0 = y;
        drag_v0 = (mods & 1) ? roll.target : yaw.target;
        drag_v1 = pitch.target;
    }

    void mouseDragged(float x, float y, float, float, int mods) {
        if (drag_kind == DragNone) return;
        beginEdit();
        gramsci::StateLock lk(stateMutex());
        const bool shift = (mods & 1) != 0;
        if (drag_kind == DragSphere) {
            const float dx = x - drag_x0, dy = y - drag_y0;
            if (shift) {
                roll.to(std::clamp(drag_v0 + dx * 0.7, -180.0, 180.0), 0.0, sr);
            } else {
                yaw.to(std::clamp(drag_v0 - dx * 0.7, -360.0, 360.0), 0.0, sr);
                pitch.to(std::clamp(drag_v1 - dy * 0.7, -180.0, 180.0), 0.0, sr);
            }
        } else {
            const float step = shift ? 0.1f : 0.8f;
            const double v = drag_v0 + (drag_y0 - y) * step;
            if (drag_kind == DragYaw) yaw.to(std::clamp(v, -360.0, 360.0), 0.0, sr);
            else if (drag_kind == DragPitch) pitch.to(std::clamp(v, -180.0, 180.0), 0.0, sr);
            else if (drag_kind == DragRoll) roll.to(std::clamp(v, -180.0, 180.0), 0.0, sr);
        }
        dirty = true;
        syncDisplayAtomics(0);
        repaint(gramsci::LAYER_ALL);
    }

    void mouseReleased(float, float, int) { drag_kind = DragNone; }
};

namespace {
void registerAmbRot() {
    static bool done = false;
    if (done) return;
    done = true;
    GrAmbRot::registerClass("gr.amb.rot~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
}  // namespace

extern "C" void setup_gr0x2eamb0x2erot_tilde(void) { registerAmbRot(); }
extern "C" void setup_gr0x2eamb0x2erot0x7e(void) { registerAmbRot(); }
