/**
 * @file phys_modal_tilde.cpp
 * @brief gr.phys.modal~ - modal membrane or plate of any shape, sized in physical units
 *
 * The modes (frequencies and shapes) are computed from the geometry (gr_modal.h); the material,
 * the size in metres and the thickness or tension set the pitch and the decay (gr_material.h).
 * Each output channel listens at its own point on the surface.
 *
 * Inlet 0: force signal applied at the strike point, and messages:
 *          bang, strike [vel] [x y], pos <x> <y>, pickup <i> <x> <y>,
 *          model <membrane|plate>, shape <rect|circle|ellipse|triangle|lshape|polygon>,
 *          polygon <x0 y0 x1 y1 ...> (metres), edge <free|supported|clamped>,
 *          material <name>, size <m>, aspect <w/h>, thickness <mm>, tension <N/m>,
 *          freq <Hz> (0 = from the dimensions), modes <n>, decay <s>, hf_damp <v>,
 *          hardness <0..2>, gain <v>, draw <0|1>, info, clear
 * Outlet 0: audio (multichannel when @outs > 1)
 * Outlet 1: "freqs ..." and "decays ..." (message info)
 *
 * Positions run from 0 to 1 over the bounding box of the shape, x to the right and y downwards.
 * In the box: click to strike, shift-drag to move the first pickup; after "draw 1", drag to draw
 * a new outline.
 */

#include "gr_material.h"
#include "gr_modal.h"
#include "gr_phys.h"
#include "gr_phys_box.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace modal = gramsci::modal;
namespace phys = gramsci::phys;

constexpr int kMaxModes = 512;
constexpr int kMaxOuts = 16;
constexpr int kHeader = 17;

const char* const kModels[] = {"membrane", "plate"};
const char* const kShapes[] = {"rect", "circle", "ellipse", "triangle", "lshape", "polygon"};
const char* const kEdges[] = {"clamped", "supported", "free"};
enum { ShapeRect, ShapeCircle, ShapeEllipse, ShapeTriangle, ShapeL, ShapePolygon, kNumShapes };

int indexOf(const char* const* list, int n, const char* s) {
    if (s && s[0] == '@') ++s;
    for (int i = 0; i < n; ++i)
        if (s && std::strcmp(list[i], s) == 0) return i;
    return -1;
}

// everything the mode computation depends on
struct Geometry {
    int model = 1, shape = ShapeRect, edge = 2, modes = 64;
    double aspect = 1.35, nu = 0.34;
    std::vector<modal::Point> polygon;   // normalised to its bounding box, 0..1
};

modal::Mask maskFor(const Geometry& g) {
    const int res = std::clamp(static_cast<int>(24 + 2.4 * std::sqrt(static_cast<double>(g.modes))), 28, 64);
    double w = g.aspect, h = 1.0;
    if (g.shape == ShapeCircle) w = 1.0;
    const int shape = g.shape;
    const std::vector<modal::Point>& poly = g.polygon;
    return modal::makeMask(w, h, res, [shape, &poly](double u, double v) {
        switch (shape) {
            case ShapeCircle:
            case ShapeEllipse: return (u - 0.5) * (u - 0.5) + (v - 0.5) * (v - 0.5) <= 0.25;
            case ShapeTriangle: return std::fabs(u - 0.5) <= 0.5 * v;
            case ShapeL: return !(u > 0.5 && v < 0.5);
            case ShapePolygon: return poly.size() >= 3 && modal::insidePolygon(poly, u, v);
            default: return true;
        }
    });
}

struct Solved {
    modal::ModeSet set;
    modal::Mask mask;
};

std::shared_ptr<Solved> computeModes(const Geometry& g) {
    auto s = std::make_shared<Solved>();
    s->mask = maskFor(g);
    s->set = modal::solve(s->mask, static_cast<modal::Model>(g.model), static_cast<modal::Edge>(g.edge), g.nu, g.modes);
    return s;
}

}  // namespace

class GrPhysModal : public gramsci::phys::Box<GrPhysModal> {
public:
    static constexpr const char* kName = "gr.phys.res.modal~";
    static constexpr const char* kSummarySample = "  membrane circle  0000.0 Hz";

    // ------------------------------------------------------------------ parameters
    Geometry geo;
    int material = 3;
    double size = 0.4, thickness_mm = 1.5, tension = 3000.0;
    double freq = 0.0, decay = 6.0, hf_damp = 0.5, hardness = 1.2, gain = 1.0;
    double strike_x = 0.31, strike_y = 0.37;
    std::array<modal::Point, kMaxOuts> pickups{};
    int outs = 1, view = 150;
    bool drawing = false;

    // ------------------------------------------------------------------ state
    std::shared_ptr<Solved> solved;
    double sr = 44100.0;
    int block = 64;
    t_sample* in_vec = nullptr;
    t_sample* out_vec = nullptr;
    t_outlet* info_out = nullptr;

    int active = 0;                        // resonators in use
    std::vector<double> a1, a2, y1, y2, in_gain, freqs, t60s;
    std::vector<double> out_gain, out_next;     // outs x kMaxModes
    std::vector<double> sin_w;
    std::vector<int> mode_of;              // resonator -> mode index
    std::atomic<bool> retune{true}, regain{true}, clear_req{false};
    std::array<phys::MalletVoice, 4> mallets{};
    int next_mallet = 0;
    std::vector<float> sample_buf;

    std::thread worker;
    std::mutex result_mutex;
    std::shared_ptr<Solved> result;
    std::atomic<bool> busy{false};
    bool again = false;
    t_clock* poll = nullptr;
    std::vector<modal::Point> sketch;      // outline being drawn, view coordinates 0..1
    bool dragging_pickup = false;

    ~GrPhysModal() {
        if (poll) clock_free(poll);
        if (worker.joinable()) worker.join();
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? sys_getsr() : 44100.0;
        for (int i = 0; i < kMaxOuts; ++i) {
            const double a = phys::kTwoPi * i / 7.0 + 2.2;
            pickups[i] = {0.5 + 0.27 * std::cos(a), 0.5 + 0.27 * std::sin(a)};
        }
        a1.assign(kMaxModes, 0.0);
        a2 = y1 = y2 = in_gain = freqs = t60s = sin_w = a1;
        mode_of.assign(kMaxModes, 0);
        out_gain.assign(static_cast<size_t>(kMaxOuts) * kMaxModes, 0.0);
        out_next = out_gain;
        sample_buf.reserve(kMaxModes);

        // the first symbols name the model and the shape; the attributes follow
        bool sawEdge = false, sawThickness = false, sawAspect = false;
        parseCreation(
            [&](int, const t_atom& a) {
                if (a.a_type != A_SYMBOL) return;
                const char* s = a.a_w.w_symbol->s_name;
                if (indexOf(kModels, 2, s) >= 0) geo.model = indexOf(kModels, 2, s);
                else if (indexOf(kShapes, kNumShapes, s) >= 0) geo.shape = indexOf(kShapes, kNumShapes, s);
            },
            [&](const std::string& key, int argc, t_atom* argv) {
                if (key == "outs") {
                    if (argc >= 1) outs = std::clamp(static_cast<int>(atom_getfloat(argv)), 1, kMaxOuts);
                    return;
                }
                sawEdge |= key == "edge";
                sawThickness |= key == "thickness";
                sawAspect |= key == "aspect";
                setParam(key, argc, argv);
            });
        if (geo.model == 0) {
            if (!sawThickness) thickness_mm = 0.25;
            geo.edge = 0;
        } else if (!sawEdge) {
            geo.edge = 2;
        }
        if (!sawAspect && geo.shape != ShapeRect && geo.shape != ShapeEllipse) geo.aspect = 1.0;
        if (!sawAspect && geo.shape == ShapeEllipse) geo.aspect = 1.5;
        geo.nu = phys::materials()[material].nu;
        solved = computeModes(geo);
        retune = regain = true;
        for (auto& m : mallets) m.init(sr, 0x30DA1u);

        poll = clock_new(this, reinterpret_cast<t_method>(&GrPhysModal::pollCallback));
        useTheme(p);
        setResizable(false, 16, 16, false);
        applySize();
        createDspOutlets(1, 1);
        info_out = hdr.out[hdr.sigoutlets];
        hdr.inlets = 1;
    }

    void applySize() {
        const float w = textWidth(kName, 8.5f) + textWidth(kSummarySample, 8.0f) + 20.0f;
        setSize(std::max(w, static_cast<float>(view)), static_cast<float>(kHeader + (view > 0 ? view : 0)));
    }

    // ------------------------------------------------------------------ mode computation
    void requestSolve() {
        if (!poll) return;            // still being created: setup() computes once
        if (busy.load()) {
            again = true;
            return;
        }
        if (worker.joinable()) worker.join();
        busy = true;
        const Geometry g = geo;
        worker = std::thread([this, g] {
            auto s = computeModes(g);
            {
                std::lock_guard<std::mutex> lk(result_mutex);
                result = s;
            }
            busy = false;
        });
        clock_delay(poll, 5.0);
    }

    static void pollCallback(GrPhysModal* x) {
        if (x->busy.load()) {
            clock_delay(x->poll, 5.0);
            return;
        }
        std::shared_ptr<Solved> s;
        {
            std::lock_guard<std::mutex> lk(x->result_mutex);
            s.swap(x->result);
        }
        if (s) {
            if (!s->set.modes()) {
                pd_error(&x->hdr.pd, "%s: this shape is too thin or too small to vibrate", kName);
            } else {
                gramsci::StateLock lk(x->stateMutex());
                x->solved = s;
                x->retune = x->regain = true;
                x->clear_req = true;
            }
            x->repaint(gramsci::LAYER_MAIN);
        }
        if (x->again) {
            x->again = false;
            x->requestSolve();
        }
    }

    // ------------------------------------------------------------------ tuning
    double modeFreq(int k) const {
        const auto& l = solved->set.lambda;
        if (freq > 0.0) return freq * l[k] / std::max(1e-9, l[0]);
        const auto& m = phys::materials()[material];
        if (solved->set.model == modal::Model::Plate)
            return phys::plateKappa(thickness_mm * 0.001, m) * l[k] / (phys::kTwoPi * size * size);
        return phys::membraneSpeed(tension, thickness_mm * 0.001, m) * l[k] / (phys::kTwoPi * size);
    }

    void tune() {
        active = 0;
        if (!solved) return;
        const double eta = phys::materials()[material].eta;
        for (int k = 0; k < solved->set.modes() && active < kMaxModes; ++k) {
            const double f = modeFreq(k);
            if (f < 12.0 || f > 0.47 * sr) continue;
            // losses: inside the material, in the supports, and to the air at high frequencies
            const double rate = f * eta / 2.199 + 1.0 / std::max(0.01, decay) + hf_damp * (f / 5000.0) * (f / 5000.0) * 4.0;
            const double t60 = 1.0 / rate;
            const double w = phys::kTwoPi * f / sr;
            const double r = std::exp(-phys::kLn1000 / (t60 * sr));
            a1[active] = 2.0 * r * std::cos(w);
            a2[active] = r * r;
            sin_w[active] = std::sin(w);
            freqs[active] = f;
            t60s[active] = t60;
            mode_of[active] = k;
            ++active;
        }
    }

    // a point outside the body is moved to the nearest place on it
    modal::Point onBody(double u, double v) const {
        if (!solved) return {u, v};
        const auto& m = solved->mask;
        const int i = std::clamp(static_cast<int>(u * m.nx), 0, m.nx - 1);
        const int j = std::clamp(static_cast<int>(v * m.ny), 0, m.ny - 1);
        if (m.at(i, j)) return {u, v};
        // towards the middle of the body, and a little past the edge (a fixed edge does not move)
        double cx = 0.0, cy = 0.0;
        int n = 0;
        for (int a = 0; a < m.nx; ++a)
            for (int b = 0; b < m.ny; ++b)
                if (m.at(a, b)) {
                    cx += (a + 0.5) / m.nx;
                    cy += (b + 0.5) / m.ny;
                    ++n;
                }
        if (!n) return {u, v};
        cx /= n;
        cy /= n;
        for (int k = 1; k <= 40; ++k) {
            const double t = std::min(1.0, k / 40.0);
            const double x = u + t * (cx - u), y = v + t * (cy - v);
            if (!m.at(std::clamp(static_cast<int>(x * m.nx), 0, m.nx - 1),
                      std::clamp(static_cast<int>(y * m.ny), 0, m.ny - 1)))
                continue;
            const double x2 = x + 0.2 * (cx - x), y2 = y + 0.2 * (cy - y);
            if (m.at(std::clamp(static_cast<int>(x2 * m.nx), 0, m.nx - 1),
                     std::clamp(static_cast<int>(y2 * m.ny), 0, m.ny - 1)))
                return {x2, y2};
            return {x, y};
        }
        // concave bodies whose middle is empty: the nearest cell
        double best = 1e9;
        modal::Point p{u, v};
        for (int a = 0; a < m.nx; ++a)
            for (int b = 0; b < m.ny; ++b) {
                if (!m.at(a, b)) continue;
                const double x = (a + 0.5) / m.nx, y = (b + 0.5) / m.ny;
                const double d = (x - u) * (x - u) + (y - v) * (y - v);
                if (d < best) {
                    best = d;
                    p = {x, y};
                }
            }
        return p;
    }

    void gains() {
        if (!solved) return;
        const modal::Point e = onBody(strike_x, strike_y);
        solved->set.sample(e.x, e.y, sample_buf);
        for (int r = 0; r < active; ++r) in_gain[r] = sample_buf[mode_of[r]] * sin_w[r];
        for (int o = 0; o < outs; ++o) {
            const modal::Point p = onBody(pickups[o].x, pickups[o].y);
            solved->set.sample(p.x, p.y, sample_buf);
            for (int r = 0; r < active; ++r) out_next[static_cast<size_t>(o) * kMaxModes + r] = sample_buf[mode_of[r]];
        }
    }

    // ------------------------------------------------------------------ DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            retune = regain = true;
            for (auto& m : mallets) m.init(sr, 0x30DA1u);
        }
        block = sp[0]->s_n;
        in_vec = sp[0]->s_vec;
        signal_setmultiout(&sp[1], outs);
        out_vec = sp[1]->s_vec;
        dsp_add(&GrPhysModal::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPhysModal*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const bool tuned = retune.exchange(false);
        if (tuned) tune();
        if (regain.exchange(false) || tuned) {
            gains();
            if (tuned) out_gain = out_next;     // same size: no allocation
        }
        if (clear_req.exchange(false)) {
            std::fill(y1.begin(), y1.end(), 0.0);
            std::fill(y2.begin(), y2.end(), 0.0);
        }
        const int n = block;
        const int M = active;
        const double scale = gain * 0.028 / std::sqrt(1.0 + M / 24.0);

        // the input may share memory with the output: build the excitation first
        constexpr int kChunk = 64;
        double exc[kChunk];
        double acc[kMaxOuts][kChunk];
        std::array<double, kMaxOuts * kChunk> out_tmp{};
        for (int start = 0; start < n; start += kChunk) {
            const int len = std::min(kChunk, n - start);
            for (int i = 0; i < len; ++i) {
                double x = static_cast<double>(in_vec[start + i]);
                for (auto& m : mallets)
                    if (m.active) x += m.nextSample();
                exc[i] = x;
            }
            for (int o = 0; o < outs; ++o) std::fill(acc[o], acc[o] + len, 0.0);
            for (int r = 0; r < M; ++r) {
                double p1 = y1[r], p2 = y2[r];
                const double c1 = a1[r], c2 = a2[r], b = in_gain[r];
                double res[kChunk];
                for (int i = 0; i < len; ++i) {
                    const double y = b * exc[i] + c1 * p1 - c2 * p2;
                    p2 = p1;
                    p1 = y;
                    res[i] = y;
                }
                y1[r] = phys::flushDenormal(p1);
                y2[r] = phys::flushDenormal(p2);
                for (int o = 0; o < outs; ++o) {
                    const size_t at = static_cast<size_t>(o) * kMaxModes + r;
                    // moving a pickup glides to the new gains over one chunk
                    double g = out_gain[at];
                    const double step = (out_next[at] - g) / len;
                    for (int i = 0; i < len; ++i) {
                        g += step;
                        acc[o][i] += g * res[i];
                    }
                    out_gain[at] = out_next[at];
                }
            }
            for (int o = 0; o < outs; ++o)
                for (int i = 0; i < len; ++i)
                    out_tmp[static_cast<size_t>(o) * kChunk + i] = acc[o][i] * scale;
            // channel blocks are contiguous: write after all inputs of this chunk were read
            for (int o = 0; o < outs; ++o)
                for (int i = 0; i < len; ++i)
                    out_vec[o * n + start + i] = static_cast<t_sample>(
                        phys::softLimit(static_cast<float>(out_tmp[static_cast<size_t>(o) * kChunk + i]), 0.92f));
        }
    }

    // ------------------------------------------------------------------ playing
    void strike(float vel, double x, double y) {
        strike_x = phys::clampd(x, 0.0, 1.0);
        strike_y = phys::clampd(y, 0.0, 1.0);
        regain = true;
        int idx = -1;
        for (int i = 0; i < static_cast<int>(mallets.size()); ++i)
            if (!mallets[i].active) {
                idx = i;
                break;
            }
        if (idx < 0) {
            idx = next_mallet;
            next_mallet = (next_mallet + 1) % static_cast<int>(mallets.size());
        }
        mallets[idx].trigger(std::max(0.0f, vel), static_cast<float>(hardness), 1.0f, sr);
    }

    void onBang(int) {
        strike(0.9f, strike_x, strike_y);
        repaint(gramsci::LAYER_MAIN);
    }

    void report() {
        if (retune.exchange(false)) {
            tune();
            gains();
            out_gain = out_next;
        }
        std::vector<t_atom> a(static_cast<size_t>(active));
        for (int i = 0; i < active; ++i) SETFLOAT(&a[i], static_cast<t_float>(t60s[i]));
        outlet_anything(info_out, gensym("decays"), active, a.data());
        for (int i = 0; i < active; ++i) SETFLOAT(&a[i], static_cast<t_float>(freqs[i]));
        outlet_anything(info_out, gensym("freqs"), active, a.data());
    }

    // x y pairs in any unit; the bounding box becomes the shape, `metres` its longest side
    bool setPolygon(const std::vector<modal::Point>& pts, double metres) {
        if (pts.size() < 3) return false;
        double x0 = pts[0].x, x1 = x0, y0 = pts[0].y, y1_ = y0;
        for (const auto& p : pts) {
            x0 = std::min(x0, p.x);
            x1 = std::max(x1, p.x);
            y0 = std::min(y0, p.y);
            y1_ = std::max(y1_, p.y);
        }
        const double w = x1 - x0, h = y1_ - y0;
        if (!(w > 1e-6) || !(h > 1e-6) || w / h > 8.0 || h / w > 8.0) return false;
        geo.polygon.clear();
        for (const auto& p : pts) geo.polygon.push_back({(p.x - x0) / w, (p.y - y0) / h});
        geo.aspect = w / h;
        geo.shape = ShapePolygon;
        if (metres > 0.0) size = phys::clampd(metres, 0.01, 20.0);
        return true;
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const bool sym = argc >= 1 && argv[0].a_type == A_SYMBOL;
        const double v = num ? static_cast<double>(atom_getfloat(argv)) : 0.0;
        auto choose = [&](const char* const* list, int n) {
            const int i = num ? static_cast<int>(v) : (sym ? indexOf(list, n, atom_getsymbol(argv)->s_name) : -1);
            return (i >= 0 && i < n) ? i : -1;
        };
        auto arg = [&](int i, double fallback) {
            return argc > i ? static_cast<double>(atom_getfloat(argv + i)) : fallback;
        };
        if (key == "strike") {
            strike(static_cast<float>(arg(0, 0.9)), arg(1, strike_x), arg(2, strike_y));
        } else if (key == "pos") {
            strike_x = phys::clampd(arg(0, strike_x), 0.0, 1.0);
            strike_y = phys::clampd(arg(1, strike_y), 0.0, 1.0);
            regain = true;
        } else if (key == "pos_x" && num) {
            strike_x = phys::clampd(v, 0.0, 1.0);
            regain = true;
        } else if (key == "pos_y" && num) {
            strike_y = phys::clampd(v, 0.0, 1.0);
            regain = true;
        } else if (key == "pickup" && argc >= 3) {
            const int i = static_cast<int>(arg(0, 0));
            if (i >= 0 && i < kMaxOuts) pickups[i] = {phys::clampd(arg(1, 0.5), 0.0, 1.0), phys::clampd(arg(2, 0.5), 0.0, 1.0)};
            regain = true;
        } else if (key == "model") {
            const int i = choose(kModels, 2);
            if (i >= 0 && i != geo.model) {
                geo.model = i;
                geo.edge = i == 0 ? 0 : 2;
                if (!restoringState()) thickness_mm = i == 0 ? 0.25 : 1.5;
                requestSolve();
            }
        } else if (key == "shape") {
            const int i = choose(kShapes, kNumShapes);
            if (i >= 0 && i != geo.shape) {
                geo.shape = i;
                if (i == ShapeCircle || i == ShapeTriangle || i == ShapeL) geo.aspect = 1.0;
                requestSolve();
            }
        } else if (key == "polygon" && argc >= 6) {
            std::vector<modal::Point> pts;
            for (int i = 0; i + 1 < argc; i += 2) pts.push_back({arg(i, 0), arg(i + 1, 0)});
            double x0 = pts[0].x, x1 = x0, y0 = pts[0].y, y1_ = y0;
            for (const auto& p : pts) {
                x0 = std::min(x0, p.x);
                x1 = std::max(x1, p.x);
                y0 = std::min(y0, p.y);
                y1_ = std::max(y1_, p.y);
            }
            if (setPolygon(pts, std::max(x1 - x0, y1_ - y0))) requestSolve();
            else pd_error(&hdr.pd, "%s: polygon needs 3 or more x y pairs and sides within 8:1", kName);
        } else if (key == "outline" && argc >= 6) {      // a saved polygon, already normalised
            geo.polygon.clear();
            for (int i = 0; i + 1 < argc; i += 2) geo.polygon.push_back({arg(i, 0), arg(i + 1, 0)});
            requestSolve();
        } else if (key == "edge") {
            const int i = choose(kEdges, 3);
            if (i >= 0 && i != geo.edge && geo.model == 1) {
                geo.edge = i;
                requestSolve();
            }
        } else if (key == "material") {
            int i = -1;
            if (num) i = std::clamp(static_cast<int>(v), 0, static_cast<int>(phys::materials().size()) - 1);
            else if (sym) i = phys::materialIndex(atom_getsymbol(argv)->s_name);
            if (i < 0) {
                pd_error(&hdr.pd, "%s: unknown material", kName);
                return true;
            }
            material = i;
            const double nu = phys::materials()[i].nu;
            const bool shapeChanges = geo.model == 1 && std::fabs(nu - geo.nu) > 0.03;
            geo.nu = nu;
            retune = true;
            if (shapeChanges) requestSolve();
        } else if (key == "size" && num) {
            size = phys::clampd(v, 0.01, 20.0);
            retune = true;
        } else if (key == "thickness" && num) {
            thickness_mm = phys::clampd(v, 0.01, 100.0);
            retune = true;
        } else if (key == "tension" && num) {
            tension = phys::clampd(v, 10.0, 100000.0);
            retune = true;
        } else if (key == "aspect" && num) {
            const double a = phys::clampd(v, 0.125, 8.0);
            if (std::fabs(a - geo.aspect) > 1e-6) {
                geo.aspect = a;
                requestSolve();
            }
        } else if (key == "freq" && num) {
            freq = v <= 0.0 ? 0.0 : phys::clampd(v, 12.0, 8000.0);
            retune = true;
        } else if (key == "note" && num) {
            const double hz = 440.0 * std::pow(2.0, (static_cast<double>(v) - 69.0) / 12.0);
            freq = phys::clampd(hz, 12.0, 8000.0);
            retune = true;
        } else if (key == "modes" && num) {
            const int n = std::clamp(static_cast<int>(v), 1, kMaxModes);
            if (n != geo.modes) {
                geo.modes = n;
                requestSolve();
            }
        } else if (key == "decay" && num) {
            decay = phys::clampd(v, 0.01, 200.0);
            retune = true;
        } else if (key == "hf_damp" && num) {
            hf_damp = phys::clampd(v, 0.0, 20.0);
            retune = true;
        } else if (key == "hardness" && num) {
            hardness = phys::clampd(v, 0.0, 2.0);
        } else if ((key == "gain" || key == "amp") && num) {
            gain = std::max(0.0, v);
        } else if (key == "view" && num) {
            view = v <= 0.0 ? 0 : std::clamp(static_cast<int>(v), 60, 600);
            if (poll) applySize();
        } else if (key == "draw") {
            drawing = !num || v != 0.0;
            sketch.clear();
        } else if (key == "outs") {
            if (!restoringState())
                post("%s: @outs takes effect when the object is created again", kName);
        } else if (key == "info") {
            report();
        } else if (key == "clear" || key == "panic") {
            clear_req = true;
            for (auto& m : mallets) m.active = false;
        } else {
            return false;
        }
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch
    void saveState(StateWriter& w) {
        if (geo.shape == ShapePolygon && !geo.polygon.empty()) {
            Atoms a;
            for (const auto& p : geo.polygon) a.f(static_cast<float>(p.x)).f(static_cast<float>(p.y));
            w.msg("outline", a);
        }
        for (int i = 0; i < outs; ++i)
            w.msg("pickup", {static_cast<float>(i), static_cast<float>(pickups[i].x), static_cast<float>(pickups[i].y)});
    }

    void restoreState(const char* selector, int argc, t_atom* argv) { setParam(selector, argc, argv); }

    // ------------------------------------------------------------------ mouse
    bool viewPoint(float mx, float my, double& u, double& v) const {
        float x0, y0, w, h;
        shapeRect(x0, y0, w, h);
        u = (mx - x0) / w;
        v = (my - y0) / h;
        return view > 0 && my > kHeader;
    }

    // where the bounding box of the shape sits in the object
    void shapeRect(float& x0, float& y0, float& w, float& h) const {
        const float side = static_cast<float>(view) - 12.0f;
        double a = 1.35;
        if (solved) a = static_cast<double>(solved->mask.nx) / solved->mask.ny;
        w = a >= 1.0 ? side : static_cast<float>(side * a);
        h = a >= 1.0 ? static_cast<float>(side / a) : side;
        x0 = (static_cast<float>(width()) - w) * 0.5f;
        y0 = kHeader + (view - h) * 0.5f;
    }

    void mousePressed(float mx, float my, int, int mods) {
        double u, v;
        if (!viewPoint(mx, my, u, v)) return;
        if (drawing) {
            sketch.assign(1, {static_cast<double>(mx) / width(), static_cast<double>(my - kHeader) / view});
        } else if (mods & 1) {
            dragging_pickup = true;
            pickups[0] = {phys::clampd(u, 0.0, 1.0), phys::clampd(v, 0.0, 1.0)};
            regain = true;
        } else if (u >= 0.0 && u <= 1.0 && v >= 0.0 && v <= 1.0) {
            strike(0.9f, u, v);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseDragged(float mx, float my, float, float, int) {
        double u, v;
        viewPoint(mx, my, u, v);
        if (drawing && !sketch.empty()) {
            const modal::Point p{phys::clampd(mx / width(), 0.0, 1.0), phys::clampd((my - kHeader) / std::max(1, view), 0.0, 1.0)};
            const auto& q = sketch.back();
            if (std::hypot((p.x - q.x) * width(), (p.y - q.y) * view) > 3.0 && sketch.size() < 400) sketch.push_back(p);
        } else if (dragging_pickup) {
            pickups[0] = {phys::clampd(u, 0.0, 1.0), phys::clampd(v, 0.0, 1.0)};
            regain = true;
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseReleased(float, float, int) {
        dragging_pickup = false;
        if (!drawing || sketch.empty()) return;
        std::vector<modal::Point> pts;
        for (const auto& p : sketch) pts.push_back({p.x * width(), p.y * view});
        sketch.clear();
        if (setPolygon(pts, 0.0)) {
            drawing = false;
            requestSolve();
        }
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_header);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 4.0f);
        if (!isPlugDataBackend()) {
            g.setColor(c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 4.0f, 1.0f);
        }
        const float cy = kHeader * 0.5f;
        float x = 6.0f;
        x += drawObjectName(g, kName, x, cy, 8.5f, c_text, c_header);
        char rest[96];
        summary(rest, sizeof rest);
        g.setColor(c_dim);
        drawTextCY(g, rest, x, cy, textWidth(rest, 8.0f) + 4.0f, 8.0f);
        if (view <= 0 || !solved) return;

        if (drawing) {
            g.setColor(c_dim);
            drawTextCY(g, "drag to draw the outline", 8.0f, kHeader + 10.0f, W - 16.0f, 8.0f);
            g.setColor(c_text);
            for (size_t i = 1; i < sketch.size(); ++i)
                g.drawLine(static_cast<float>(sketch[i - 1].x * W), static_cast<float>(kHeader + sketch[i - 1].y * view),
                           static_cast<float>(sketch[i].x * W), static_cast<float>(kHeader + sketch[i].y * view), 1.5f);
            return;
        }
        float x0, y0, w, h;
        shapeRect(x0, y0, w, h);
        const auto& m = solved->mask;
        const float cw = w / m.nx, ch = h / m.ny;
        g.setColor(c_border);
        for (int i = 0; i < m.nx; ++i) {
            int j = 0;
            while (j < m.ny) {
                if (!m.at(i, j)) {
                    ++j;
                    continue;
                }
                int k = j;
                while (k < m.ny && m.at(i, k)) ++k;
                g.fillRect(x0 + i * cw, y0 + j * ch, cw + 0.6f, (k - j) * ch + 0.2f);
                j = k;
            }
        }
        const modal::Point e = onBody(strike_x, strike_y);
        g.setColor(c_text);
        g.fillEllipse(x0 + static_cast<float>(e.x) * w - 4.0f, y0 + static_cast<float>(e.y) * h - 4.0f, 8.0f, 8.0f);
        for (int o = 0; o < outs; ++o) {
            const modal::Point p = onBody(pickups[o].x, pickups[o].y);
            const float px = x0 + static_cast<float>(p.x) * w, py = y0 + static_cast<float>(p.y) * h;
            g.strokeEllipse(px - 3.5f, py - 3.5f, 7.0f, 7.0f, 1.4f);
            if (outs > 1) {
                char t[8];
                std::snprintf(t, sizeof t, "%d", o);
                drawTextCY(g, t, px + 5.0f, py, 16.0f, 7.5f);
            }
        }
        if (busy.load()) {
            g.setColor(c_dim);
            drawTextCY(g, "computing...", 8.0f, H - 8.0f, W - 16.0f, 8.0f);
        }
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        std::vector<const char*> mats;
        for (const auto& m : phys::materials()) mats.push_back(m.name);
        b.section("Shape");
        b.addCombo("Model", "model", geo.model, {"membrane", "plate"});
        b.addCombo("Shape", "shape", geo.shape, {"rect", "circle", "ellipse", "triangle", "lshape", "polygon"});
        b.addCombo("Plate edge", "edge", geo.edge, {"clamped", "supported", "free"});
        b.addFloat("Width / height", "aspect", static_cast<float>(geo.aspect), 0.125f, 8.0f);
        b.section("Physical dimensions");
        b.addCombo("Material", "material", material, mats);
        b.addFloat("Longest side (m)", "size", static_cast<float>(size), 0.01f, 20.0f);
        b.addFloat("Thickness (mm)", "thickness", static_cast<float>(thickness_mm), 0.01f, 100.0f);
        b.addFloat("Membrane tension (N/m)", "tension", static_cast<float>(tension), 10.0f, 100000.0f);
        if (solved && solved->set.modes()) {
            char t[64];
            std::snprintf(t, sizeof t, "%.1f Hz, %d modes", modeFreq(0), solved->set.modes());
            b.addInfo("Lowest mode", t);
        }
        b.addFloat("Lowest mode (Hz, 0 = from the dimensions)", "freq", static_cast<float>(freq), 0.0f, 8000.0f);
        b.addFloat("MIDI note", "note", static_cast<float>(69.0 + 12.0 * std::log2(std::max(12.0, freq > 0.0 ? freq : 220.0) / 440.0)), 12.0f, 120.0f);
        b.section("Sound");
        b.addInt("Number of modes", "modes", geo.modes, 1, kMaxModes);
        b.addFloat("Decay of the supports (s)", "decay", static_cast<float>(decay), 0.01f, 200.0f);
        b.addFloat("High-frequency damping", "hf_damp", static_cast<float>(hf_damp), 0.0f, 20.0f);
        b.addFloat("Mallet hardness", "hardness", static_cast<float>(hardness), 0.0f, 2.0f);
        b.addFloat("Strike x", "pos_x", static_cast<float>(strike_x), 0.0f, 1.0f);
        b.addFloat("Strike y", "pos_y", static_cast<float>(strike_y), 0.0f, 1.0f);
        b.addFloat("Gain", "gain", static_cast<float>(gain), 0.0f, 16.0f);
        b.addInt("Output channels (applies when the object is created again)", "outs", outs, 1, kMaxOuts);
        b.section("Appearance");
        b.addInt("Size of the shape view (0 = hidden)", "view", view, 0, 600);
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        const double f = (solved && solved->set.modes()) ? modeFreq(0) : 0.0;
        std::snprintf(o, n, "  %s %s  %.1f Hz", kModels[geo.model], kShapes[geo.shape], f);
    }
};

namespace {
void registerPhysModal() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysModal::registerClass("gr.phys.res.modal~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    GrPhysModal::registerAlias("gr.phys.modal~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2eres0x2emodal_tilde(void) { registerPhysModal(); }
extern "C" void setup_gr0x2ephys0x2eres0x2emodal0x7e(void) { registerPhysModal(); }
extern "C" void setup_gr0x2ephys0x2emodal_tilde(void) { registerPhysModal(); }
extern "C" void setup_gr0x2ephys0x2emodal0x7e(void) { registerPhysModal(); }
