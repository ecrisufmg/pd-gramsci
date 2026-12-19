/**
 * @file amb_manipulate_tilde.cpp
 * @brief gr.amb.manipulate~ - warping of an Ambisonics sound field: zoom, squeeze and focus
 *
 * One multichannel Ambisonics inlet and outlet of the same width, and a control outlet for info. Each effect
 * moves or scales the plane waves of the field and is realized as one matrix of the harmonics (least squares
 * fit at the order of the input, so strong moves lose some precision at low orders):
 *
 *   zoom <amount>     sources move away from (positive) or towards (negative) a direction, as with a camera zoom:
 *                     the region around the direction widens and the rest is pushed to the back (Lorentz map)
 *   squeeze <k>       elevations are pressed towards the horizon (0..1) or towards the poles (-1..0)
 *   focus <dB>        gain of the directions around an axis (raised cosine over a width); the rest is unchanged
 *
 * Moves take an optional time in ms (@ramp is the default); the matrix is refreshed about every 10 ms while
 * something moves and faded in between, so there are no clicks.
 *
 * Interface: a compact 26 px header bar showing zoom, squeeze and focus, with an expand toggle. Expanded, it
 * draws the warped spherical grid (Lorentz zoom + elevation squeeze) and the focus cone around its axis;
 * drag to aim the direction, Shift+drag vertically for zoom, Alt+drag vertically for focus, double-click to reset.
 *
 * Attributes: @zoom @squeeze @focus @width (deg) @dir <azi elev> @zoomdir <azi elev> @focusdir <azi elev>
 *             @ramp @expanded @w @height @guifps @theme @keep @presetname.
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

const char* const kObj = "gr.amb.manipulate~";

}  // namespace

class GrAmbManipulate : public gramsci::Object<GrAmbManipulate> {
public:
    static constexpr float kCompactH = 17.0f;
    static constexpr float kHeaderH = 17.0f;
    static constexpr float kMinExpanded = 110.0f;
    static constexpr float kMinWidth = 230.0f;

    // control & DSP parameters
    amb::Fit fit;
    amb::Mixer mixer;
    amb::Ramp zoom, squeeze, zazi, zel;
    amb::Ramp focus, width_deg, fazi, fel;
    double ramp_ms = 30.0;

    double sr = 48000.0;
    int block = 0, nin = 0, order = 0, nmix = 1;
    // the order of the bus: (order + 1)^2 channels in and out; -1 = follow the input
    static constexpr int kDefOrd = 3;
    int ord = kDefOrd, ord_args = kDefOrd;
    int nsig = 0;                   // channels arriving at the inlet
    int warned_sig = -1;
    ob::Menu menu;
    bool menu_opened = false;       // the menu expanded the object (it folds back when the menu closes)
    long interval = 512, since = 0;
    bool ready = false, dirty = true, fresh = true;
    const t_sample* in = nullptr;
    t_sample* out = nullptr;
    std::vector<float> scratch, matrix;

    // display state published from DSP (or control when DSP is idle)
    std::atomic<float> disp_zoom{0.0f}, disp_sq{0.0f}, disp_zaz{0.0f}, disp_zel{0.0f};
    std::atomic<float> disp_focus{0.0f}, disp_width{60.0f}, disp_faz{0.0f}, disp_fel{0.0f};
    std::atomic<int> disp_order{-1};
    float last_disp[8] = {0, 0, 0, 0, 0, 60, 0, 0};
    int last_order = -1;

    // UI state
    bool expanded = false;
    float expanded_height = 186.0f;
    int expected_w = 0, expected_h = 0;
    bool dark = true;
    gramsci::Color c_bg, c_header, c_border, c_grid, c_text, c_dim, c_accent, c_graph, c_ok, c_warn, c_sel;
    t_clock* gui_clock = nullptr;

    enum DragKind { DragNone = 0, DragZoom, DragSqueeze, DragFocus, DragDir };
    int drag_kind = DragNone;
    float drag_x0 = 0.0f, drag_y0 = 0.0f;
    double drag_v0 = 0.0, drag_v1 = 0.0, drag_v2 = 0.0, drag_v3 = 0.0;

    ~GrAmbManipulate() {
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
        width_deg.set(60.0);

        zoom.set(std::clamp(p.getPositionalFloat(0, p.getFloat("zoom", 0.0f)), -1.0f, 1.0f));
        squeeze.set(std::clamp(p.getFloat("squeeze", 0.0f), -1.0f, 1.0f));
        focus.set(std::clamp(p.getFloat("focus", 0.0f), -60.0f, 24.0f));
        width_deg.set(std::clamp(p.getFloat("width focuswidth", 60.0f), 1.0f, 180.0f));
        ramp_ms = std::max(0.0f, p.getFloat("ramp", 30.0f));

        auto applyDir = [&](const char* keys, amb::Ramp& az, amb::Ramp& el) {
            const auto v = p.getFloatList(keys);
            if (v.size() >= 2) {
                az.set(v[0]);
                el.set(std::clamp(v[1], -90.0f, 90.0f));
            }
        };
        applyDir("dir", zazi, zel);
        applyDir("dir", fazi, fel);
        applyDir("zoomdir", zazi, zel);
        applyDir("focusdir", fazi, fel);
        if (p.has("zazi")) zazi.set(p.getFloat("zazi", 0.0f));
        if (p.has("zel")) zel.set(std::clamp(p.getFloat("zel", 0.0f), -90.0f, 90.0f));
        if (p.has("fazi")) fazi.set(p.getFloat("fazi", 0.0f));
        if (p.has("fel")) fel.set(std::clamp(p.getFloat("fel", 0.0f), -90.0f, 90.0f));

        for (amb::Ramp* r : {&zoom, &squeeze, &zazi, &zel, &focus, &width_deg, &fazi, &fel}) r->set(r->target);

        ord = p.getString("ord order") == "auto" ? -1
                                                 : std::clamp(static_cast<int>(p.getFloat("ord order", static_cast<float>(kDefOrd))), 0, amb::kMaxOrder);
        ord_args = ord;
        expanded = p.getBool("expanded expand", false);
        const float box_w = std::max(kMinWidth, p.getFloat("w boxwidth", 384.0f));
        const float box_h = p.getFloat("height h", 186.0f);
        if (box_h >= kMinExpanded) expanded_height = box_h;
        setGuiFps(std::clamp(p.getFloat("guifps fps", 20.0f), 1.0f, 120.0f));

        useTheme(p);
        createDspOutlets(1, 1);
        hdr.inlets = 1;
        setResizable(true, static_cast<int>(kMinWidth), static_cast<int>(kCompactH), false);
        sizeTo(box_w, expanded ? expanded_height : kCompactH);

        syncDisplayAtomics(0);
        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrAmbManipulate::onGuiTick));
        clock_delay(gui_clock, 1000.0 / static_cast<double>(guiFps()));
    }

    // ---------------------------------------------------------------- warp & matrix
    static amb::Vec3 warpPoint(const amb::Vec3& e, double alpha, const amb::Vec3& za, double sq) {
        constexpr double kPi = 3.14159265358979323846;
        amb::Vec3 v = e;
        if (alpha != 0.0) {
            const double mu = v[0] * za[0] + v[1] * za[1] + v[2] * za[2];
            const double mu2 = (mu + alpha) / (1.0 + alpha * mu);
            amb::Vec3 t = {v[0] - mu * za[0], v[1] - mu * za[1], v[2] - mu * za[2]};
            const double tl = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
            const double s = std::sqrt(std::max(0.0, 1.0 - mu2 * mu2));
            if (tl > 1e-9) {
                for (int k = 0; k < 3; ++k)
                    v[static_cast<size_t>(k)] = mu2 * za[static_cast<size_t>(k)] + s * t[static_cast<size_t>(k)] / tl;
            } else {
                for (int k = 0; k < 3; ++k) v[static_cast<size_t>(k)] = mu2 * za[static_cast<size_t>(k)];
            }
        }
        if (sq != 0.0) {
            const double h = std::sqrt(std::max(0.0, v[0] * v[0] + v[1] * v[1]));
            const double el = std::asin(std::clamp(v[2], -1.0, 1.0));
            const double el2 = sq > 0.0 ? el * (1.0 - sq)
                                        : (el < 0.0 ? -1.0 : 1.0) * (kPi * 0.5 - (kPi * 0.5 - std::fabs(el)) * (1.0 + sq));
            const double h2 = std::cos(el2);
            if (h > 1e-9) {
                v[0] *= h2 / h;
                v[1] *= h2 / h;
            } else {
                v[0] = h2;
                v[1] = 0.0;
            }
            v[2] = std::sin(el2);
        }
        return v;
    }

    bool anyActive() const {
        for (const amb::Ramp* r : {&zoom, &squeeze, &zazi, &zel, &focus, &width_deg, &fazi, &fel})
            if (r->active()) return true;
        return false;
    }

    void advanceAll(long n) {
        for (amb::Ramp* r : {&zoom, &squeeze, &zazi, &zel, &focus, &width_deg, &fazi, &fel}) r->advance(n);
    }

    void syncDisplayAtomics(long ahead) {
        disp_zoom.store(static_cast<float>(zoom.at(ahead)), std::memory_order_relaxed);
        disp_sq.store(static_cast<float>(squeeze.at(ahead)), std::memory_order_relaxed);
        disp_zaz.store(static_cast<float>(zazi.at(ahead)), std::memory_order_relaxed);
        disp_zel.store(static_cast<float>(zel.at(ahead)), std::memory_order_relaxed);
        disp_focus.store(static_cast<float>(focus.at(ahead)), std::memory_order_relaxed);
        disp_width.store(static_cast<float>(width_deg.at(ahead)), std::memory_order_relaxed);
        disp_faz.store(static_cast<float>(fazi.at(ahead)), std::memory_order_relaxed);
        disp_fel.store(static_cast<float>(fel.at(ahead)), std::memory_order_relaxed);
    }

    void buildMatrix(long ahead) {
        const double alpha = -std::clamp(zoom.at(ahead), -0.95, 0.95);
        const double sq = std::clamp(squeeze.at(ahead), -1.0, 1.0);
        const amb::Vec3 za = amb::dirFromAngles(zazi.at(ahead), zel.at(ahead));
        const double fdb = focus.at(ahead);
        const double gain = std::pow(10.0, fdb / 20.0);
        const double w = std::clamp(width_deg.at(ahead), 1.0, 180.0) * 0.017453292519943295;
        const amb::Vec3 fa = amb::dirFromAngles(fazi.at(ahead), fel.at(ahead));
        constexpr double kPi = 3.14159265358979323846;

        fit.build(
            [&](const amb::Vec3& e, amb::Vec3& o, double& g) {
                const amb::Vec3 v = warpPoint(e, alpha, za, sq);
                o = v;
                g = 1.0;
                if (fdb != 0.0) {
                    const double c = std::clamp(v[0] * fa[0] + v[1] * fa[1] + v[2] * fa[2], -1.0, 1.0);
                    const double theta = std::acos(c);
                    const double hh = theta < w ? 0.5 * (1.0 + std::cos(kPi * theta / w)) : 0.0;
                    g = 1.0 + (gain - 1.0) * hh;
                }
            },
            false, matrix);
    }

    // ---------------------------------------------------------------- DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sp[0]->s_sr > 0 ? sp[0]->s_sr : 48000.0;
        block = sp[0]->s_n;
        nsig = std::max(1, static_cast<int>(sp[0]->s_nchans));
        nin = ord >= 0 ? amb::channelsForOrder(ord) : nsig;
        order = std::min(amb::orderFromChannels(nin), amb::kMaxOrder);
        nmix = amb::channelsForOrder(order);
        ready = fit.init(order);
        mixer.setup(order, false);
        in = sp[0]->s_vec;
        signal_setmultiout(&sp[1], nin);
        out = sp[1]->s_vec;
        scratch.assign(static_cast<size_t>(nin) * block, 0.0f);
        interval = std::max<long>(block, ((512 + block - 1) / std::max(1, block)) * block);
        dirty = fresh = true;
        since = 0;
        disp_order.store(order, std::memory_order_relaxed);
        repaint(gramsci::LAYER_ALL);
        dsp_add(&GrAmbManipulate::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrAmbManipulate*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const int n = block;
        if (!ready || n <= 0) {
            if (out && n > 0) std::memset(out, 0, static_cast<size_t>(nin) * n * sizeof(t_sample));
            return;
        }
        if ((dirty || anyActive()) && since <= 0) {
            buildMatrix(interval);
            mixer.retarget(matrix, fresh ? 0 : interval);
            fresh = dirty = false;
            since = interval;
        }
        since -= n;
        // a fixed order: extra input channels are dropped, missing ones stay silent
        std::memcpy(scratch.data(), in, static_cast<size_t>(std::min(nin, nsig)) * n * sizeof(t_sample));
        mixer.process(scratch.data(), out, n);
        if (nin > nmix)
            std::memcpy(out + static_cast<size_t>(nmix) * n, scratch.data() + static_cast<size_t>(nmix) * n,
                        static_cast<size_t>(nin - nmix) * n * sizeof(t_sample));
        advanceAll(n);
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

    static void onGuiTick(GrAmbManipulate* self) {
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
        const float cur[8] = {
            self->disp_zoom.load(std::memory_order_relaxed), self->disp_sq.load(std::memory_order_relaxed),
            self->disp_zaz.load(std::memory_order_relaxed),  self->disp_zel.load(std::memory_order_relaxed),
            self->disp_focus.load(std::memory_order_relaxed), self->disp_width.load(std::memory_order_relaxed),
            self->disp_faz.load(std::memory_order_relaxed),  self->disp_fel.load(std::memory_order_relaxed),
        };
        const int ord = self->disp_order.load(std::memory_order_relaxed);
        bool diff = ord != self->last_order;
        for (int i = 0; i < 8; ++i)
            if (std::fabs(cur[i] - self->last_disp[i]) > 0.002f) diff = true;
        if (diff) {
            for (int i = 0; i < 8; ++i) self->last_disp[i] = cur[i];
            self->last_order = ord;
            self->repaint(gramsci::LAYER_MAIN);
        }
        clock_delay(self->gui_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }

    // ---------------------------------------------------------------- messages
    int ctrlOutlet() const { return hdr.sigoutlets; }

    void outputInfo() {
        t_atom a[4];
        SETFLOAT(&a[0], static_cast<t_float>(zoom.target));
        SETFLOAT(&a[1], static_cast<t_float>(zazi.target));
        SETFLOAT(&a[2], static_cast<t_float>(zel.target));
        outletAnything(ctrlOutlet(), gensym("zoom"), 3, a);
        SETFLOAT(&a[0], static_cast<t_float>(squeeze.target));
        outletAnything(ctrlOutlet(), gensym("squeeze"), 1, a);
        SETFLOAT(&a[0], static_cast<t_float>(focus.target));
        SETFLOAT(&a[1], static_cast<t_float>(width_deg.target));
        SETFLOAT(&a[2], static_cast<t_float>(fazi.target));
        SETFLOAT(&a[3], static_cast<t_float>(fel.target));
        outletAnything(ctrlOutlet(), gensym("focus"), 4, a);
        SETFLOAT(&a[0], static_cast<t_float>(order));
        outletAnything(ctrlOutlet(), gensym("order"), 1, a);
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
        auto val = [&](int i) { return static_cast<double>(amb::num(argv, i)); };
        auto bad = [&](const char* usage) { pd_error(&hdr.pd, "%s: usage: %s", kObj, usage); };
        const bool n0 = amb::isNum(argc, argv, 0) && std::isfinite(amb::num(argv, 0));
        auto fnum = [&](float d) { return amb::isNum(argc, argv, 0) ? amb::num(argv, 0) : d; };

        if (m == "zoom") {
            if (!n0) return bad("zoom <-1..1> [ms]  or  zoom <amount> <azi> <elev> [ms]"), true;
            double t = ms(1);
            if (argc >= 3 && amb::isNum(argc, argv, 1) && amb::isNum(argc, argv, 2)) {
                t = ms(3);
                zazi.to(val(1), t, sr);
                zel.to(std::clamp(val(2), -90.0, 90.0), t, sr);
            }
            zoom.to(std::clamp(val(0), -1.0, 1.0), t, sr);
        } else if (m == "squeeze") {
            if (!n0) return bad("squeeze <-1..1> [ms]"), true;
            squeeze.to(std::clamp(val(0), -1.0, 1.0), ms(1), sr);
        } else if (m == "focus") {
            if (!n0) return bad("focus <dB> [ms]  or  focus <dB> <width> <azi> <elev> [ms]"), true;
            double t = ms(1);
            if (argc >= 4 && amb::isNum(argc, argv, 1) && amb::isNum(argc, argv, 2) && amb::isNum(argc, argv, 3)) {
                t = ms(4);
                width_deg.to(std::clamp(val(1), 1.0, 180.0), t, sr);
                fazi.to(val(2), t, sr);
                fel.to(std::clamp(val(3), -90.0, 90.0), t, sr);
            }
            focus.to(std::clamp(val(0), -60.0, 24.0), t, sr);
        } else if (m == "width" || m == "focuswidth") {
            if (!n0) return bad("width <degrees> [ms]"), true;
            width_deg.to(std::clamp(val(0), 1.0, 180.0), ms(1), sr);
        } else if (m == "dir" || m == "zoomdir" || m == "focusdir") {
            if (argc < 2 || !amb::isNum(argc, argv, 0) || !amb::isNum(argc, argv, 1)) return bad("dir <azi> <elev> [ms]"), true;
            const double t = ms(2);
            if (m != "focusdir") { zazi.to(val(0), t, sr); zel.to(std::clamp(val(1), -90.0, 90.0), t, sr); }
            if (m != "zoomdir") { fazi.to(val(0), t, sr); fel.to(std::clamp(val(1), -90.0, 90.0), t, sr); }
        } else if (m == "zazi") {
            if (n0) zazi.to(val(0), def_ms, sr);
        } else if (m == "zel") {
            if (n0) zel.to(std::clamp(val(0), -90.0, 90.0), def_ms, sr);
        } else if (m == "fazi") {
            if (n0) fazi.to(val(0), def_ms, sr);
        } else if (m == "fel") {
            if (n0) fel.to(std::clamp(val(0), -90.0, 90.0), def_ms, sr);
        } else if (m == "ramp") {
            if (n0) ramp_ms = std::max(0.0f, amb::num(argv, 0));
            else bad("ramp <ms>");
        } else if (m == "reset") {
            const double t = ms(0);
            zoom.to(0, t, sr);
            squeeze.to(0, t, sr);
            focus.to(0, t, sr);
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
            if (n0 && amb::num(argv, 0) > 0.0f) setGuiFps(std::clamp(amb::num(argv, 0), 1.0f, 120.0f));
            return true;
        } else if (m == "dark") {
            dark = fnum(1.0f) != 0.0f;
            clearThemeName();
        } else {
            return false;
        }
        dirty = true;
        if (!ready) {
            for (amb::Ramp* r : {&zoom, &squeeze, &zazi, &zel, &focus, &width_deg, &fazi, &fel}) r->set(r->target);
        }
        syncDisplayAtomics(0);
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    // ---------------------------------------------------------------- properties & presets
    void declareProperties(PropertyBuilder& b) {
        b.section("Warp");
        b.addFloat("Zoom", "zoom", static_cast<float>(zoom.target), -1.0f, 1.0f);
        b.addFloat("Zoom azimuth (deg)", "zazi", static_cast<float>(zazi.target), -180.0f, 180.0f);
        b.addFloat("Zoom elevation (deg)", "zel", static_cast<float>(zel.target), -90.0f, 90.0f);
        b.addFloat("Squeeze", "squeeze", static_cast<float>(squeeze.target), -1.0f, 1.0f);

        b.section("Focus");
        b.addFloat("Focus gain (dB)", "focus", static_cast<float>(focus.target), -60.0f, 24.0f);
        b.addFloat("Focus width (deg)", "focuswidth", static_cast<float>(width_deg.target), 1.0f, 180.0f);
        b.addFloat("Focus azimuth (deg)", "fazi", static_cast<float>(fazi.target), -180.0f, 180.0f);
        b.addFloat("Focus elevation (deg)", "fel", static_cast<float>(fel.target), -90.0f, 90.0f);
        b.addFloat("Ramp (ms)", "ramp", static_cast<float>(ramp_ms), 0.0f, 10000.0f);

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
        w.msg("zoom", {static_cast<float>(zoom.target), static_cast<float>(zazi.target), static_cast<float>(zel.target), 0.0f});
        w.msg("squeeze", {static_cast<float>(squeeze.target), 0.0f});
        w.msg("focus", {static_cast<float>(focus.target), static_cast<float>(width_deg.target),
                        static_cast<float>(fazi.target), static_cast<float>(fel.target), 0.0f});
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
    bool nameFits(float W) const { return W >= 32.0f + textWidth(kObj, 9.0f) + badgeWidth() + 185.0f; }
    ob::Box badgeAt(float W) const {
        ob::Box b = ob::badgeBox(*this, 0.0f, headerHeight(), badgeText());
        b.x = nameFits(W) ? 16.0f + textWidth(kObj, 9.0f) : 8.0f;
        return b;
    }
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

    void headerLayout(float W, Cell& cz, Cell& cs, Cell& cf) const {
        const float start = cellsStart(W);
        const float avail = std::max(120.0f, W - 22.0f - start);
        const float cw = avail / 3.0f;
        cz = {start, cw - 2.0f};
        cs = {start + cw, cw - 2.0f};
        cf = {start + 2.0f * cw, cw - 2.0f};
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
        const float wx = -ay, wy = ax, wz = az;
        constexpr float kCamY = -24.0f * 0.0174532925f;
        constexpr float kCamP = 24.0f * 0.0174532925f;
        const float cyy = std::cos(kCamY), syy = std::sin(kCamY);
        const float ccp = std::cos(kCamP), ssp = std::sin(kCamP);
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

        const float zv = disp_zoom.load(std::memory_order_relaxed);
        const float sqv = disp_sq.load(std::memory_order_relaxed);
        const float zaz = disp_zaz.load(std::memory_order_relaxed);
        const float zel_v = disp_zel.load(std::memory_order_relaxed);
        const float fv = disp_focus.load(std::memory_order_relaxed);
        const float wv = disp_width.load(std::memory_order_relaxed);
        const float faz = disp_faz.load(std::memory_order_relaxed);
        const float fel_v = disp_fel.load(std::memory_order_relaxed);

        const float cy = hh * 0.5f;
        if (nameFits(W)) drawObjectName(g, kObj, 8.0f, cy, 8.5f, c_text, c_header);
        ob::drawBadge(*this, g, badgeAt(W), badgeText(), mismatch(), menu.open, badgeColors());

        Cell cz, cs, cf;
        headerLayout(W, cz, cs, cf);
        char buf[32];
        std::snprintf(buf, sizeof buf, "Z %+.2f", static_cast<double>(zv));
        g.setColor(std::fabs(zv) > 0.01f ? c_sel : c_text);
        drawTextCY(g, buf, cz.x, cy, cz.w, 10.0f);

        std::snprintf(buf, sizeof buf, "S %+.2f", static_cast<double>(sqv));
        g.setColor(std::fabs(sqv) > 0.01f ? c_graph : c_text);
        drawTextCY(g, buf, cs.x, cy, cs.w, 10.0f);

        std::snprintf(buf, sizeof buf, "F %+.1fdB", static_cast<double>(fv));
        g.setColor(fv > 0.1f ? c_ok : (fv < -0.1f ? c_warn : c_text));
        drawTextCY(g, buf, cf.x, cy, cf.w, 10.0f);

        drawArrow(g, W, hh);

        if (expanded) {
            g.setColor(c_border);
            g.drawLine(0.0f, hh, W, hh, 1.0f);

            const float bodyH = H - hh;
            const float cx = W * 0.5f;
            const float cy3 = hh + bodyH * 0.5f;
            const float R = std::max(24.0f, std::min(W - 28.0f, bodyH - 24.0f) * 0.44f);

            g.setColor(c_border.withAlpha(0.75f));
            g.strokeEllipse(cx - R, cy3 - R, 2.0f * R, 2.0f * R, 1.0f);

            const double alpha = -std::clamp(static_cast<double>(zv), -0.95, 0.95);
            const double sq = std::clamp(static_cast<double>(sqv), -1.0, 1.0);
            const amb::Vec3 za = amb::dirFromAngles(zaz, zel_v);
            const amb::Vec3 fa = amb::dirFromAngles(faz, fel_v);

            constexpr int kSegs = 48;
            constexpr float kTwoPi = 6.28318530718f;
            constexpr float kDeg = 0.017453292519943295f;

            // reference equator (faint)
            g.setColor(c_grid.withAlpha(0.35f));
            for (int i = 0; i < kSegs; ++i) {
                const float a0 = kTwoPi * i / kSegs, a1 = kTwoPi * (i + 1) / kSegs;
                float x0, y0, z0, x1, y1, z1;
                projectAmb(std::cos(a0), std::sin(a0), 0.0f, cx, cy3, R, x0, y0, z0);
                projectAmb(std::cos(a1), std::sin(a1), 0.0f, cx, cy3, R, x1, y1, z1);
                g.drawLine(x0, y0, x1, y1, 0.7f);
            }

            // warped meridians and parallels
            auto drawWarpedCurve = [&](auto&& sampler, const gramsci::Color& col, float lw) {
                for (int i = 0; i < kSegs; ++i) {
                    const float t0 = kTwoPi * i / kSegs, t1 = kTwoPi * (i + 1) / kSegs;
                    const amb::Vec3 p0 = warpPoint(sampler(t0), alpha, za, sq);
                    const amb::Vec3 p1 = warpPoint(sampler(t1), alpha, za, sq);
                    float x0, y0, z0, x1, y1, z1;
                    projectAmb(static_cast<float>(p0[0]), static_cast<float>(p0[1]), static_cast<float>(p0[2]), cx, cy3, R, x0, y0, z0);
                    projectAmb(static_cast<float>(p1[0]), static_cast<float>(p1[1]), static_cast<float>(p1[2]), cx, cy3, R, x1, y1, z1);
                    const bool front = (z0 + z1) >= 0.0f;
                    g.setColor(col.withAlpha(front ? 0.8f : 0.22f));
                    g.drawLine(x0, y0, x1, y1, front ? lw : lw * 0.7f);
                }
            };

            for (int azDeg : {0, 45, 90, 135}) {
                const double a = azDeg * kDeg;
                const double ca = std::cos(a), sa = std::sin(a);
                drawWarpedCurve([ca, sa](float t) -> amb::Vec3 {
                    const double ct = std::cos(t), st = std::sin(t);
                    return {ct * ca, ct * sa, st};
                }, c_dim, 0.9f);
            }
            for (int elDeg : {-45, 45}) {
                const double e = elDeg * kDeg;
                const double ce = std::cos(e), se = std::sin(e);
                drawWarpedCurve([ce, se](float t) -> amb::Vec3 {
                    return {ce * std::cos(t), ce * std::sin(t), se};
                }, c_dim, 0.9f);
            }
            drawWarpedCurve([](float t) -> amb::Vec3 {
                return {std::cos(t), std::sin(t), 0.0};
            }, c_graph, 1.35f);

            // focus cone around fa
            amb::Vec3 upRef = std::fabs(fa[2]) < 0.9 ? amb::Vec3{0.0, 0.0, 1.0} : amb::Vec3{1.0, 0.0, 0.0};
            amb::Vec3 u = {
                upRef[1] * fa[2] - upRef[2] * fa[1],
                upRef[2] * fa[0] - upRef[0] * fa[2],
                upRef[0] * fa[1] - upRef[1] * fa[0]
            };
            const double ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
            if (ul > 1e-9) { u[0] /= ul; u[1] /= ul; u[2] /= ul; }
            amb::Vec3 v = {
                fa[1] * u[2] - fa[2] * u[1],
                fa[2] * u[0] - fa[0] * u[2],
                fa[0] * u[1] - fa[1] * u[0]
            };
            const gramsci::Color fcol = fv > 0.1f ? c_ok : (fv < -0.1f ? c_warn : c_accent);
            const float falpha = std::fabs(fv) > 0.1f ? 0.9f : 0.45f;
            const double wrad = std::clamp(static_cast<double>(wv), 1.0, 180.0) * kDeg;
            auto drawCone = [&](double ang, float lw, float aMul) {
                const double ca = std::cos(ang), sa = std::sin(ang);
                for (int i = 0; i < kSegs; ++i) {
                    const float t0 = kTwoPi * i / kSegs, t1 = kTwoPi * (i + 1) / kSegs;
                    auto cpt = [&](float t) -> amb::Vec3 {
                        const double ct = std::cos(t), st = std::sin(t);
                        return {
                            ca * fa[0] + sa * (ct * u[0] + st * v[0]),
                            ca * fa[1] + sa * (ct * u[1] + st * v[1]),
                            ca * fa[2] + sa * (ct * u[2] + st * v[2])
                        };
                    };
                    const amb::Vec3 p0 = cpt(t0), p1 = cpt(t1);
                    float x0, y0, z0, x1, y1, z1;
                    projectAmb(static_cast<float>(p0[0]), static_cast<float>(p0[1]), static_cast<float>(p0[2]), cx, cy3, R, x0, y0, z0);
                    projectAmb(static_cast<float>(p1[0]), static_cast<float>(p1[1]), static_cast<float>(p1[2]), cx, cy3, R, x1, y1, z1);
                    const bool front = (z0 + z1) >= 0.0f;
                    g.setColor(fcol.withAlpha(falpha * aMul * (front ? 1.0f : 0.3f)));
                    g.drawLine(x0, y0, x1, y1, lw);
                }
            };
            drawCone(wrad, 1.5f, 1.0f);
            if (std::fabs(fv) > 0.1f) drawCone(wrad * 0.5, 1.0f, 0.55f);

            // focus axis marker
            {
                float fx, fy, fz;
                projectAmb(static_cast<float>(fa[0]), static_cast<float>(fa[1]), static_cast<float>(fa[2]), cx, cy3, R, fx, fy, fz);
                g.setColor(fcol.withAlpha(fz >= 0.0f ? 0.95f : 0.45f));
                g.drawLine(cx, cy3, fx, fy, 1.5f);
                g.fillEllipse(fx - 3.8f, fy - 3.8f, 7.6f, 7.6f);
            }
            // zoom axis marker if different from focus axis
            if (std::fabs(zaz - faz) > 0.5f || std::fabs(zel_v - fel_v) > 0.5f) {
                float zx, zy, zz;
                projectAmb(static_cast<float>(za[0]), static_cast<float>(za[1]), static_cast<float>(za[2]), cx, cy3, R, zx, zy, zz);
                g.setColor(c_accent.withAlpha(zz >= 0.0f ? 0.95f : 0.45f));
                g.drawLine(cx, cy3, zx, zy, 1.3f);
                g.strokeEllipse(zx - 4.0f, zy - 4.0f, 8.0f, 8.0f, 1.5f);
            }

            // corner readouts
            char left[48], right[48];
            std::snprintf(left, sizeof left, "dir %.0f, %.0f", static_cast<double>(faz), static_cast<double>(fel_v));
            const int ord = disp_order.load(std::memory_order_relaxed);
            if (ord >= 0) std::snprintf(right, sizeof right, "w %.0f  O%d", static_cast<double>(wv), ord);
            else std::snprintf(right, sizeof right, "w %.0f", static_cast<double>(wv));
            g.setColor(c_dim);
            g.drawText(left, 8.0f, H - 15.0f, W * 0.55f, 9.0f);
            const float rw = textWidth(right, 9.0f);
            g.drawText(right, W - rw - 8.0f, H - 15.0f, rw + 4.0f, 9.0f);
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
            Cell cz, cs, cf;
            headerLayout(W, cz, cs, cf);
            if (hitCell(cz, x) || hitCell(cs, x) || hitCell(cf, x)) {
                const int k = hitCell(cz, x) ? DragZoom : (hitCell(cs, x) ? DragSqueeze : DragFocus);
                amb::Ramp& r = (k == DragZoom) ? zoom : ((k == DragSqueeze) ? squeeze : focus);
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
            zoom.to(0.0, ramp_ms, sr);
            squeeze.to(0.0, ramp_ms, sr);
            focus.to(0.0, ramp_ms, sr);
            dirty = true;
            syncDisplayAtomics(0);
            repaint(gramsci::LAYER_ALL);
            return;
        }
        drag_kind = DragDir;
        drag_x0 = x;
        drag_y0 = y;
        drag_v0 = fazi.target;
        drag_v1 = fel.target;
        drag_v2 = zoom.target;
        drag_v3 = focus.target;
    }

    void mouseDragged(float x, float y, float, float, int mods) {
        if (drag_kind == DragNone) return;
        beginEdit();
        gramsci::StateLock lk(stateMutex());
        const bool shift = (mods & 1) != 0;
        const bool alt = (mods & 2) != 0;
        if (drag_kind == DragDir) {
            const float dx = x - drag_x0, dy = y - drag_y0;
            if (shift) {
                zoom.to(std::clamp(drag_v2 + (drag_y0 - y) * 0.008, -1.0, 1.0), 0.0, sr);
            } else if (alt) {
                focus.to(std::clamp(drag_v3 + (drag_y0 - y) * 0.3, -60.0, 24.0), 0.0, sr);
            } else {
                double az = std::fmod(drag_v0 - dx * 0.8, 360.0);
                if (az > 180.0) az -= 360.0;
                if (az <= -180.0) az += 360.0;
                const double el = std::clamp(drag_v1 - dy * 0.8, -90.0, 90.0);
                zazi.to(az, 0.0, sr);
                zel.to(el, 0.0, sr);
                fazi.to(az, 0.0, sr);
                fel.to(el, 0.0, sr);
            }
        } else if (drag_kind == DragZoom) {
            const float step = shift ? 0.002f : 0.008f;
            zoom.to(std::clamp(drag_v0 + (drag_y0 - y) * step, -1.0, 1.0), 0.0, sr);
        } else if (drag_kind == DragSqueeze) {
            const float step = shift ? 0.002f : 0.008f;
            squeeze.to(std::clamp(drag_v0 + (drag_y0 - y) * step, -1.0, 1.0), 0.0, sr);
        } else if (drag_kind == DragFocus) {
            const float step = shift ? 0.05f : 0.25f;
            focus.to(std::clamp(drag_v0 + (drag_y0 - y) * step, -60.0, 24.0), 0.0, sr);
        }
        dirty = true;
        syncDisplayAtomics(0);
        repaint(gramsci::LAYER_ALL);
    }

    void mouseReleased(float, float, int) { drag_kind = DragNone; }
};

namespace {
void registerAmbManipulate() {
    static bool done = false;
    if (done) return;
    done = true;
    GrAmbManipulate::registerClass("gr.amb.manipulate~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
}  // namespace

extern "C" void setup_gr0x2eamb0x2emanipulate_tilde(void) { registerAmbManipulate(); }
extern "C" void setup_gr0x2eamb0x2emanipulate0x7e(void) { registerAmbManipulate(); }
