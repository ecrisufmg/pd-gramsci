/**
 * @file spat_speakers.cpp
 * @brief gr.spat.speakers: 3D spherical loudspeaker arrangement editor (real & imaginary speakers)
 *
 * Outlet 0 carries the decoder setup for [gr.amb.dec~] (`layout` / `speakers` / `route` / `imaginary`, and `speaker`
 * while one is dragged), outlet 1 the speaker positions for [gr.spat.3d] and [gr.spat.2d] (`speakers3d` /
 * `imaginary`) and outlet 2 selection, count, camera and dump messages. The right inlet takes the info output of
 * [gr.amb.dec~] and updates the picture without sending anything back to the decoder, so the two objects can be
 * connected both ways.
 *
 * Real speakers come first in the list, imaginary ones after them: the index of a real speaker is the one the
 * decoder uses.
 */

#include "gramsci.hpp"
#include "gr_scene.h"
#include "gr_sphere.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace plane = gramsci::plane;
namespace sphere = gramsci::sphere;

constexpr float kMinExtent = 0.5f, kMaxExtent = sphere::kMaxRadius;

}  // namespace

class GrSpatSpeakers : public gramsci::Object<GrSpatSpeakers> {
public:
    using Color = gramsci::Color;
    using Graphics = gramsci::Graphics;
    using Spk3D = sphere::Spk3D;

    enum OutletIdx { OutDec = 0, OutPan = 1, OutInfo = 2 };
    enum class Drag { None, Speaker, Orbit, FieldAz, FieldEl, FieldR, FieldCh, Zoom };
    enum Item { BandPrev, Readout, BandNext, FieldAz, FieldEl, FieldR, FieldCh, RealImag, Add, Remove };

    std::vector<Spk3D> spk;
    std::vector<Spk3D> initial_spk;
    std::string layout = "5.1.4";
    std::string initial_layout = "5.1.4";
    int selected = 0;

    sphere::Camera cam;
    float extent = 1.25f;
    float initial_extent = 1.25f;
    bool zoom_slider = false;
    plane::ZoomSlider zoom;
    bool show_spokes = true;
    bool show_droplines = true;
    bool show_head = true;
    bool show_labels = true;
    float fps = 30.0f;
    plane::Style st;
    std::string declared_spk;

    Drag drag = Drag::None;
    Spk3D drag_start{};
    int drag_index = -1;
    int drag_channel = 0;
    float press_x = 0.0f, press_y = 0.0f;
    float cam_yaw0 = 0.0f, cam_pitch0 = 0.0f;
    bool constrain = false;
    bool alt_drag = false;
    int hover_idx = -1;
    plane::ClickTimer clicks;

    // the info report of [gr.amb.dec~] being received on the right inlet
    std::string sync_layout;
    std::vector<Spk3D> sync_list;
    int sync_expected = 0;
    double sync_time = -1.0;          // logical time of the last complete report: imaginary speakers follow it

    t_clock* output_clock = nullptr;  // properties
    t_clock* sync_clock = nullptr;    // panners, after a report of the decoder

    gramsci::scene::Client scene_;
    gramsci::scene::LinkSync link_sync_;
    bool spk_explicit_ = false;
    bool restored_keep_ = false;
    std::string pending_scene_;
    bool scene_pending_ = false;

    ~GrSpatSpeakers() {
        link_sync_.stop();
        scene_.shutdown();
        if (output_clock) clock_free(output_clock);
        if (sync_clock) clock_free(sync_clock);
    }

    void initScene(const std::string& initialScene) {
        gramsci::scene::Callbacks cb;
        cb.getSpeakersPrio = [this]() -> int {
            if (restored_keep_) return gramsci::scene::PrioKeep;
            return spk_explicit_ ? gramsci::scene::PrioExplicit : gramsci::scene::PrioDefault;
        };
        cb.getSpeakers = [this](std::vector<gramsci::spk::Speaker>& out, float& unit, int& subCh) {
            out = spk;
            unit = 1.0f;
            subCh = -1;
        };
        cb.onSpkFull = [this](const std::vector<gramsci::spk::Speaker>& list, float, int) {
            if (list.empty()) return;
            spk = list;
            layout = "custom";
            clampSelection();
            redraw();
        };
        cb.onSpkOne = [this](int idx, const gramsci::spk::Speaker& sp) {
            if (idx < 0 || idx >= count()) return;
            spk[static_cast<size_t>(idx)] = sp;
            layout = "custom";
            redraw();
        };
        scene_.init(gramsci::scene::Role::Speakers, std::move(cb));
        if (!initialScene.empty()) scene_.setScene(initialScene, hdr.canvas, true);
    }

    void onTheme(const gramsci::theme::Theme& t) { st.theme(t); }
    void redraw() { repaint(gramsci::LAYER_MAIN); }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        sphere::layoutByName("5.1.4", spk, &layout);
        std::string word;
        const auto named = p.getValues("layout");
        if (!named.empty()) word = sphere::layoutWord(named[0]);
        else if (p.positionalCount() > 0) word = sphere::layoutWord(p.positional()[0]);
        if (!word.empty() && !sphere::layoutByName(word, spk, &layout)) {
            const int n = named.empty() ? static_cast<int>(p.getPositionalFloat(0, 0.0f)) : 0;
            if (n > 0) {
                spk = sphere::speakerRing(n, 180.0f / static_cast<float>(std::min(n, 64)));
                layout = "custom";
            } else {
                pd_error(this, "gr.spat.speakers: unknown layout '%s'", word.c_str());
            }
        }

        const auto spv = p.getValues("speakers3d");
        if (!spv.empty()) parseSpeakers3D(spv);
        const auto spv2 = p.getValues("speakers");
        if (!spv2.empty()) parseSpeakers2D(spv2);
        const auto imv = p.getValues("imaginary");
        if (!imv.empty()) applyImaginarySpec(imv);

        extent = std::clamp(p.getFloat("extent", extent), kMinExtent, kMaxExtent);
        initial_extent = extent;
        zoom_slider = p.getBool("zoomslider", false);
        show_spokes = p.getBool("spokes", true);
        show_droplines = p.getBool("droplines", true);
        show_head = p.getBool("head", true);
        show_labels = p.getBool("labels", true);
        fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);

        const std::string view = p.getString("view", "3d");
        if (view == "top") cam.setPreset(sphere::ViewPreset::Top);
        else if (view == "front") cam.setPreset(sphere::ViewPreset::Front);
        else if (view == "side") cam.setPreset(sphere::ViewPreset::Side);
        else cam.setPreset(sphere::ViewPreset::View3D);

        selected = std::clamp(static_cast<int>(p.getFloat("select", 0.0f)), 0, count() - 1);
        initial_spk = spk;
        initial_layout = layout;

        const float size = p.getFloat("size", 0.0f);
        const float w = p.getFloat("width w", size > 0.0f ? size : 320.0f);
        setSize(w, p.getFloat("height h", size > 0.0f ? size : w + 40.0f));
        st.expandedH = std::max(height(), 140);
        if (!st.expanded) setSize(width(), static_cast<int>(plane::kHeaderH));
        setResizable(true, 120, static_cast<int>(plane::kHeaderH), false);

        st.palette(p.getBool("dark", true) && !p.getBool("light", false));
        st.label = "gr.spat.speakers";
        st.flagsFrom(p);
        useTheme(p);
        if (st.colorsFrom(p)) markManualColors();

        if (!named.empty() || p.positionalCount() > 0 || p.has("speakers3d") || p.has("speakers") || p.has("imaginary"))
            spk_explicit_ = true;
        output_clock = clock_new(this, reinterpret_cast<t_method>(&GrSpatSpeakers::onOutputClock));
        sync_clock = clock_new(this, reinterpret_cast<t_method>(&GrSpatSpeakers::onSyncClock));
        initScene(p.getString("scene", ""));
        createInlets(2);
        createOutlets(3);
        link_sync_.start(&hdr.pd, hdr.canvas, 2, hdr.out[2], &scene_);
    }

    // ------------------------------------------------------------------ model helpers
    int count() const { return static_cast<int>(spk.size()); }

    int realCount() const {
        int n = 0;
        for (const auto& s : spk) if (!s.imaginary) ++n;
        return n;
    }

    int realIndexOf(int idx) const {
        if (idx < 0 || idx >= count() || spk[static_cast<size_t>(idx)].imaginary) return -1;
        int r = 0;
        for (int i = 0; i < idx; ++i)
            if (!spk[static_cast<size_t>(i)].imaginary) ++r;
        return r;
    }

    void clampSelection() {
        if (spk.empty()) spk.push_back({0.0f, 0.0f, 1.0f, false, 1.0f, "C"});
        selected = std::clamp(selected, 0, count() - 1);
    }

    // keeps real speakers before imaginary ones, and the selection on the same speaker
    void normalize() {
        if (spk.empty()) clampSelection();
        std::vector<Spk3D> next;
        next.reserve(spk.size());
        int moved = 0;
        for (int pass = 0; pass < 2; ++pass) {
            for (int i = 0; i < count(); ++i) {
                if (spk[static_cast<size_t>(i)].imaginary != (pass == 1)) continue;
                if (i == selected) moved = static_cast<int>(next.size());
                next.push_back(spk[static_cast<size_t>(i)]);
            }
        }
        spk = std::move(next);
        selected = moved;
        clampSelection();
    }

    // output channel of each real speaker; those without one take the first channel left free
    std::vector<int> channels() const {
        std::vector<int> out;
        std::vector<bool> used(1024, false);
        for (const auto& s : spk)
            if (!s.imaginary && s.channel >= 0 && s.channel < 1024) used[static_cast<size_t>(s.channel)] = true;
        int free = 0;
        for (const auto& s : spk) {
            if (s.imaginary) continue;
            if (s.channel >= 0) { out.push_back(s.channel); continue; }
            while (free < 1023 && used[static_cast<size_t>(free)]) ++free;
            used[static_cast<size_t>(free)] = true;
            out.push_back(free);
        }
        return out;
    }

    bool needsRoute() const {
        const auto ch = channels();
        for (size_t i = 0; i < ch.size(); ++i)
            if (ch[i] != static_cast<int>(i)) return true;
        return false;
    }

    // channel actually used by speaker `idx` (a real one); -1 for an imaginary speaker
    int effectiveChannel(int idx) const {
        const int r = realIndexOf(idx);
        const auto ch = channels();
        return r >= 0 && r < static_cast<int>(ch.size()) ? ch[static_cast<size_t>(r)] : -1;
    }

    // gives the real speaker `idx` the output channel `ch` (negative: its own number, as in route auto) and swaps it
    // with the speaker that had it, so that no two speakers share a channel; every speaker then keeps an explicit one
    void setChannel(int idx, int ch, bool emit = true) {
        if (idx < 0 || idx >= count() || spk[static_cast<size_t>(idx)].imaginary) return;
        const int r = realIndexOf(idx);
        std::vector<int> eff = channels();
        if (ch < 0) ch = r;
        ch = std::clamp(ch, 0, 255);
        for (size_t k = 0; k < eff.size(); ++k)
            if (static_cast<int>(k) != r && eff[k] == ch) eff[k] = eff[static_cast<size_t>(r)];
        eff[static_cast<size_t>(r)] = ch;
        size_t k = 0;
        for (auto& s : spk)
            if (!s.imaginary) s.channel = eff[k++];
        layout = "custom";
        redraw();
        if (!emit) return;
        scene_.publishSpeakers(spk);
        emitPositions(OutPan);
        emitDecoderSetup();
    }

    // replaces the real speakers; imaginary ones go as well
    void replaceSpeakers(std::vector<Spk3D> next, const std::string& name) {
        spk = std::move(next);
        layout = name;
        normalize();
    }

    bool applyLayout(const std::string& word) {
        std::vector<Spk3D> next;
        std::string name;
        if (!sphere::layoutByName(word, next, &name)) return false;
        replaceSpeakers(std::move(next), name);
        return true;
    }

    // the name the layout in use gives to speaker i
    std::string defaultName(int i) const {
        std::vector<Spk3D> v;
        if (layout == "custom" || !sphere::layoutByName(layout, v)) return "";
        return i >= 0 && i < static_cast<int>(v.size()) ? v[static_cast<size_t>(i)].name : "";
    }

    void parseSpeakers3D(const std::vector<gramsci::AtomValue>& w) {
        std::vector<Spk3D> parsed;
        std::string name = layout;
        if (sphere::parseSpkList(w, parsed, name, true) && !parsed.empty()) {
            replaceSpeakers(std::move(parsed), name);
        } else {
            pd_error(this, "gr.spat.speakers: speakers3d takes a layout, ring <n> [offset] [el], or triples <az el r ...>");
        }
    }

    void parseSpeakers2D(const std::vector<gramsci::AtomValue>& w) {
        std::vector<Spk3D> parsed;
        std::string name = layout;
        if (sphere::parseSpkList(w, parsed, name, false) && !parsed.empty()) {
            replaceSpeakers(std::move(parsed), name);
        } else {
            pd_error(this, "gr.spat.speakers: speakers takes a layout, ring <n> [offset], or pairs <az el ...>");
        }
    }

    // imaginary clear | imaginary <az> <el> [gain]
    bool applyImaginarySpec(const std::vector<gramsci::AtomValue>& w) {
        if (w.size() == 1 && w[0].raw == "clear") {
            spk.erase(std::remove_if(spk.begin(), spk.end(), [](const Spk3D& s) { return s.imaginary; }), spk.end());
            clampSelection();
            return true;
        }
        if (w.size() >= 2 && !w[0].is_symbol && !w[1].is_symbol && count() < gramsci::amb::kMaxSpeakers) {
            Spk3D im;
            im.az = sphere::wrap180(w[0].f);
            im.el = std::clamp(w[1].f, -90.0f, 90.0f);
            im.imaginary = true;
            im.gain = (w.size() >= 3 && !w[2].is_symbol) ? std::clamp(w[2].f, 0.0f, 1.0f) : 1.0f;
            spk.push_back(im);
            return true;
        }
        pd_error(this, "gr.spat.speakers: imaginary takes clear, or azimuth, elevation and an optional gain");
        return false;
    }

    // the layout name, or the real speakers as triples (the properties field)
    std::string speakerSummary() const {
        if (layout != "custom") return layout;
        std::ostringstream ss;
        for (const auto& s : spk) {
            if (s.imaginary) continue;
            if (ss.tellp() > 0) ss << ' ';
            ss << sphere::compactText(s.az) << ' ' << sphere::compactText(s.el) << ' ' << sphere::compactText(s.r);
        }
        return ss.str();
    }

    // ------------------------------------------------------------------ output
    void emitImaginary(int outlet) {
        for (const auto& s : spk) {
            if (!s.imaginary) continue;
            Atoms im;
            im.f(s.az).f(s.el).f(s.gain);
            outletAnything(outlet, gensym("imaginary"), static_cast<int>(im.v.size()), im.v.data());
        }
    }

    void emitDecoderSetup() {
        if (layout != "custom" && sphere::isAmbDecLayout(layout)) {
            // the decoder's own "stereo" is a pair of virtual microphones; the speakers shown are at 30 degrees
            const std::string name = layout == "stereo" ? "stereo_allrad" : layout;
            t_atom a;
            SETSYMBOL(&a, gensym(name.c_str()));
            outletAnything(OutDec, gensym("layout"), 1, &a);       // also clears the decoder's imaginary speakers
        } else {
            Atoms real;
            for (const auto& s : spk)
                if (!s.imaginary) real.f(s.az).f(s.el);
            outletAnything(OutDec, gensym("speakers"), static_cast<int>(real.v.size()), real.v.data());
            if (needsRoute()) {
                Atoms route;
                for (int c : channels()) route.f(static_cast<float>(c));
                outletAnything(OutDec, gensym("route"), static_cast<int>(route.v.size()), route.v.data());
            }
            Atoms clr;
            clr.s("clear");
            outletAnything(OutDec, gensym("imaginary"), static_cast<int>(clr.v.size()), clr.v.data());
        }
        emitImaginary(OutDec);
        bool anyR = false;
        Atoms rad;
        for (const auto& s : spk) {
            if (!s.imaginary) {
                if (std::fabs(s.r - 1.0f) > 1e-4f) anyR = true;
                rad.f(s.r);
            }
        }
        if (anyR && !rad.v.empty())
            outletAnything(OutDec, gensym("radii"), static_cast<int>(rad.v.size()), rad.v.data());
    }

    void emitPositions(int outlet) {
        Atoms sp;
        for (const auto& s : spk)
            if (!s.imaginary) sp.f(s.az).f(s.el).f(s.r);
        outletAnything(outlet, gensym("speakers3d"), static_cast<int>(sp.v.size()), sp.v.data());
        Atoms clr;
        clr.s("clear");
        outletAnything(outlet, gensym("imaginary"), static_cast<int>(clr.v.size()), clr.v.data());
        emitImaginary(outlet);
        if (outlet == OutPan) {
            if (needsRoute()) {
                Atoms route;
                for (int c : channels()) route.f(static_cast<float>(c));
                outletAnything(outlet, gensym("route"), static_cast<int>(route.v.size()), route.v.data());
            } else {
                t_atom a;
                SETSYMBOL(&a, gensym("auto"));
                outletAnything(outlet, gensym("route"), 1, &a);
            }
        }
    }

    void emitCount() {
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(realCount()));
        SETFLOAT(&a[1], static_cast<t_float>(count() - realCount()));
        outletAnything(OutInfo, gensym("count"), 2, a);
    }

    void emitCamera() {
        t_atom a[2];
        SETFLOAT(&a[0], cam.yaw);
        SETFLOAT(&a[1], cam.pitch);
        outletAnything(OutInfo, gensym("cam"), 2, a);
    }

    // right to left
    void emitAll() {
        scene_.publishSpeakers(spk);
        emitCount();
        emitPositions(OutPan);
        emitDecoderSetup();
    }

    // one speaker was moved
    void emitMoved(int idx) {
        if (idx >= 0 && idx < count()) scene_.publishSpeakerOne(idx, spk[static_cast<size_t>(idx)]);
        emitPositions(OutPan);
        const int r = realIndexOf(idx);
        if (r >= 0) {
            const auto& s = spk[static_cast<size_t>(idx)];
            t_atom a[4];
            SETFLOAT(&a[0], static_cast<t_float>(r));
            SETFLOAT(&a[1], s.az);
            SETFLOAT(&a[2], s.el);
            SETFLOAT(&a[3], s.r);
            outletAnything(OutDec, gensym("speaker"), 4, a);
        } else {
            emitDecoderSetup();
        }
    }

    static void onOutputClock(GrSpatSpeakers* x) {
        gramsci::StateLock lk(x->stateMutex());
        if (x->scene_pending_) {
            x->scene_pending_ = false;
            x->scene_.setScene(x->pending_scene_, x->hdr.canvas, false);
        }
        x->emitAll();
    }

    static void onSyncClock(GrSpatSpeakers* x) {
        gramsci::StateLock lk(x->stateMutex());
        x->scene_.publishSpeakers(x->spk);
        x->emitCount();
        x->emitPositions(OutPan);
    }

    // ------------------------------------------------------------------ report of [gr.amb.dec~]
    void commitSync() {
        std::vector<Spk3D> known;
        std::string name;
        bool same = sphere::layoutByName(sync_layout, known, &name) && known.size() == sync_list.size();
        for (size_t i = 0; same && i < known.size(); ++i)
            same = std::abs(sphere::wrap180(known[i].az - sync_list[i].az)) < 0.01f &&
                   std::abs(known[i].el - sync_list[i].el) < 0.01f;
        if (same)
            for (size_t i = 0; i < known.size(); ++i) sync_list[i].name = known[i].name;
        beginEdit();
        replaceSpeakers(sync_list, same ? name : "custom");
        sync_time = clock_getlogicaltime();
        redraw();
        clock_delay(sync_clock, 0.0);
    }

    void onInlet(int idx, t_symbol* s, int argc, t_atom* argv) {
        if (idx != 1 || !s) return;
        const std::string sel = s->s_name;
        auto num = [&](int i) { return i < argc && argv[i].a_type == A_FLOAT ? atom_getfloat(&argv[i]) : 0.0f; };
        if (sel == "layout" && argc >= 1) {
            sync_layout = sphere::layoutWord(gramsci::AtomValue::fromAtom(argv[0]));
            sync_expected = 0;
            sync_time = -1.0;
        } else if (sel == "speakers" && argc == 1) {
            sync_expected = std::clamp(static_cast<int>(num(0)), 0, gramsci::amb::kMaxSpeakers);
            sync_list.clear();
            sync_time = -1.0;
        } else if (sel == "speaker" && argc >= 3 && sync_expected > 0) {
            if (static_cast<int>(num(0)) != static_cast<int>(sync_list.size())) return;
            Spk3D sp;
            sp.az = sphere::wrap180(num(1));
            sp.el = std::clamp(num(2), -90.0f, 90.0f);
            sp.channel = argc >= 4 ? static_cast<int>(num(3)) : -1;
            if (argc >= 5) sp.r = std::clamp(num(4), 0.05f, sphere::kMaxRadius);
            sync_list.push_back(sp);
            if (static_cast<int>(sync_list.size()) == sync_expected) {
                sync_expected = 0;
                commitSync();
            }
        } else if (sel == "radii" && argc >= 1) {
            bool changed = false;
            int rIdx = 0;
            for (auto& sp : spk) {
                if (sp.imaginary) continue;
                if (rIdx >= argc) break;
                const float nr = std::clamp(num(rIdx), 0.05f, sphere::kMaxRadius);
                if (std::abs(sp.r - nr) > 1e-4f) {
                    sp.r = nr;
                    changed = true;
                }
                ++rIdx;
            }
            if (changed) {
                beginEdit();
                redraw();
                clock_delay(sync_clock, 0.0);
            }
        } else if (sel == "imaginary" && argc >= 2 && sync_time == clock_getlogicaltime()) {
            if (applyImaginarySpec(sphere::toAtomValues(argc, argv))) redraw();
        }
        // method, weights, norm, order, channels and sub do not concern the speakers
    }

    // ------------------------------------------------------------------ geometry & bar
    plane::Layout lay() const {
        return plane::layout(static_cast<float>(width()), static_cast<float>(height()), st,
                             -extent, -extent, 2.0f * extent, zoom_slider);
    }

    std::vector<plane::Slot> barSlots() const {
        const float fw = textWidth("az -180", 8.0f) + 6.0f;
        const std::vector<plane::SlotSpec> left = {
            {BandPrev, 11.0f, 0.0f}, {Readout, textWidth("00/00", 8.0f) + 4.0f, 0.0f}, {BandNext, 11.0f, 0.0f},
            {FieldAz, fw, 4.0f}, {FieldEl, textWidth("el -90", 8.0f) + 6.0f, 2.0f},
            {FieldR, textWidth("r 0.00", 8.0f) + 6.0f, 2.0f},
            {FieldCh, textWidth("ch 00", 8.0f) + 6.0f, 2.0f},
            {RealImag, textWidth("imag", 8.0f) + 8.0f, 4.0f}};
        const std::vector<plane::SlotSpec> right = {{Add, 14.0f, 6.0f}, {Remove, 14.0f, 0.0f}};
        return plane::barLayout(static_cast<float>(width()), left, right);
    }

    int hitSpeaker(const plane::Layout& L, float x, float y) const {
        const sphere::SphereGeom sg = sphere::makeGeom(L, extent);
        int best = -1;
        float bestZ = -1e9f;
        for (int i = 0; i < count(); ++i) {
            const auto& s = spk[static_cast<size_t>(i)];
            const sphere::Vec3f w = sphere::toWorld(s.az, s.el, s.r);
            const sphere::Proj p = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            if (std::hypot(x - p.sx, y - p.sy) <= 10.5f) {
                if (i == selected || p.camZ > bestZ) {
                    best = i;
                    bestZ = p.camZ + (i == selected ? 0.5f : 0.0f);
                }
            }
        }
        return best;
    }

    void selectSpeaker(int i, bool output) {
        if (spk.empty()) return;
        selected = std::clamp(i, 0, count() - 1);
        redraw();
        if (output) {
            t_atom a;
            SETFLOAT(&a, static_cast<t_float>(selected));
            outletAnything(OutInfo, gensym("select"), 1, &a);
        }
    }

    void cycleLayout(int dir, bool output) {
        const auto& list = sphere::layoutNames();
        int idx = dir > 0 ? -1 : 0;      // from a custom arrangement: the first or the last one
        for (size_t i = 0; i < list.size(); ++i)
            if (layout == list[i]) idx = static_cast<int>(i);
        idx = (idx + dir + static_cast<int>(list.size())) % static_cast<int>(list.size());
        applyLayout(list[static_cast<size_t>(idx)]);
        redraw();
        if (output) emitAll();
    }

    void addSpeaker(Spk3D s, bool output) {
        if (count() >= gramsci::amb::kMaxSpeakers) {
            pd_error(this, "gr.spat.speakers: at most %d speakers", gramsci::amb::kMaxSpeakers);
            return;
        }
        s.az = sphere::wrap180(s.az);
        s.el = std::clamp(s.el, -90.0f, 90.0f);
        s.r = std::clamp(s.r, 0.05f, sphere::kMaxRadius);
        s.imaginary = false;
        s.channel = -1;
        spk.push_back(std::move(s));
        layout = "custom";
        selected = count() - 1;
        normalize();
        redraw();
        if (output) {
            emitAll();
            selectSpeaker(selected, true);
        }
    }

    void removeSpeaker(int i, bool output) {
        if (i < 0 || i >= count()) return;
        if (!spk[static_cast<size_t>(i)].imaginary && realCount() <= 1) return;
        if (!spk[static_cast<size_t>(i)].imaginary) layout = "custom";
        spk.erase(spk.begin() + i);
        if (selected > i) --selected;
        clampSelection();
        redraw();
        if (output) {
            emitAll();
            selectSpeaker(selected, true);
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
            const float chip0 = headerChipX0(), chip1 = headerChipX1();
            if (chip1 > chip0 && x >= chip0 && x <= chip1) {
                cycleLayout(shift ? -1 : 1, true);
                return;
            }
            for (const auto& c : sphere::headerViewChips(*this, static_cast<float>(width()))) {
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

        const int hit = hitSpeaker(L, x, y);
        if (hit >= 0) {
            selectSpeaker(hit, true);
            if (dbl) {
                toggleRealImag(hit, true);
                return;
            }
            drag = Drag::Speaker;
            drag_index = hit;
            drag_start = spk[static_cast<size_t>(hit)];
            return;
        }

        if (dbl) {
            // double click on empty space: a speaker on the side of the sphere that faces the viewer
            const sphere::SphereGeom sg = sphere::makeGeom(L, extent);
            float az = 0.0f, el = 0.0f, r = 1.0f;
            sphere::Vec3f right, up, eye;
            cam.basis(right, up, eye);
            const float du = (x - sg.cx) / std::max(10.0f, sg.unitR / sg.extent);
            const float dv = -(y - sg.cy) / std::max(10.0f, sg.unitR / sg.extent);
            const float depth = std::sqrt(std::max(0.0f, 1.0f - du * du - dv * dv));
            sphere::worldToSpherical(right.x * du + up.x * dv + eye.x * depth, right.y * du + up.y * dv + eye.y * depth,
                                     right.z * du + up.z * dv + eye.z * depth, az, el, r);
            addSpeaker({az, el, 1.0f, false, 1.0f, ""}, true);
            return;
        }

        drag = Drag::Orbit;
        cam_yaw0 = cam.yaw;
        cam_pitch0 = cam.pitch;
    }

    void toggleRealImag(int idx, bool output) {
        if (idx < 0 || idx >= count()) return;
        auto& s = spk[static_cast<size_t>(idx)];
        if (!s.imaginary && realCount() <= 1) return;
        s.imaginary = !s.imaginary;
        s.channel = -1;
        s.name.clear();
        selected = idx;
        layout = "custom";
        normalize();
        redraw();
        if (output) emitAll();
    }

    // the first direction around `s` that no speaker occupies (the decoder rejects two in the same place)
    Spk3D freeDirection(Spk3D s) const {
        auto taken = [&](const Spk3D& c) {
            const sphere::Vec3f a = sphere::toWorld(c.az, c.el);
            for (const auto& o : spk) {
                const sphere::Vec3f b = sphere::toWorld(o.az, o.el);
                if (a.x * b.x + a.y * b.y + a.z * b.z > 0.985f) return true;
            }
            return false;
        };
        const float el = s.el, az = s.az;
        for (float de : {0.0f, 30.0f, -30.0f, 60.0f, -60.0f}) {
            for (int k = 1; k <= 12; ++k) {
                s.el = std::clamp(el + de, -90.0f, 90.0f);
                s.az = sphere::wrap180(az + 30.0f * static_cast<float>(k));
                if (!taken(s)) return s;
            }
        }
        return s;
    }

    void pressBar(float x, bool dbl) {
        const int item = plane::slotAt(barSlots(), x);
        drag_index = selected;
        drag_start = spk[static_cast<size_t>(selected)];
        switch (item) {
            case BandPrev: selectSpeaker((selected + count() - 1) % count(), true); break;
            case BandNext: selectSpeaker((selected + 1) % count(), true); break;
            case FieldAz: drag = Drag::FieldAz; break;
            case FieldEl: drag = Drag::FieldEl; break;
            case FieldR:
                if (dbl) {
                    spk[static_cast<size_t>(selected)].r = 1.0f;
                    redraw();
                    emitPositions(OutPan);
                } else {
                    drag = Drag::FieldR;
                }
                break;
            case FieldCh:
                if (spk[static_cast<size_t>(selected)].imaginary) break;
                if (dbl) {
                    setChannel(selected, -1);       // back to the automatic channel
                } else {
                    drag_channel = effectiveChannel(selected);
                    drag = Drag::FieldCh;
                }
                break;
            case RealImag: toggleRealImag(selected, true); break;
            case Add: {
                Spk3D n = drag_start;
                n.name.clear();
                addSpeaker(freeDirection(n), true);
                break;
            }
            case Remove: removeSpeaker(selected, true); break;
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
        if (drag == Drag::FieldCh) {
            // one channel per 7 pixels, upwards = higher
            const int ch = std::clamp(drag_channel + static_cast<int>(std::lround((press_y - y) / 7.0f)), 0, 255);
            if (ch != effectiveChannel(drag_index)) setChannel(drag_index, ch);
            return;
        }
        Spk3D& s = spk[static_cast<size_t>(drag_index)];
        Spk3D next = s;
        const float dy = y - press_y;
        if (drag == Drag::FieldAz) {
            next.az = sphere::wrap180(drag_start.az - dy * 1.0f);
        } else if (drag == Drag::FieldEl) {
            next.el = std::clamp(drag_start.el - dy * 0.6f, -90.0f, 90.0f);
        } else if (drag == Drag::FieldR) {
            next.r = std::clamp(drag_start.r - dy * 0.01f, 0.05f, std::max(extent, drag_start.r));
        } else {
            const plane::Layout L = lay();
            const sphere::SphereGeom sg = sphere::makeGeom(L, extent);
            cam.dragPoint(drag_start.az, drag_start.el, drag_start.r, x - press_x, y - press_y, sg.unitR, sg.extent,
                          constrain, alt_drag, false, 0.05f, extent, next.az, next.el, next.r);
        }
        const bool turned = next.az != s.az || next.el != s.el;
        if (!turned && next.r == s.r) return;
        s = next;
        redraw();
        if (turned && !s.imaginary) layout = "custom";
        emitMoved(drag_index);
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
        const bool on_zoom = plane::ZoomSlider::inside(L, x, y);
        if (on_zoom != zoom.hover) {
            zoom.hover = on_zoom;
            redraw();
        }
        const int h = (L.headerH > 0.0f && y <= L.headerH) || (L.barH > 0.0f && y >= L.barY) || on_zoom
                          ? -1 : hitSpeaker(L, x, y);
        if (h != hover_idx) {
            hover_idx = h;
            redraw();
        }
    }

    // ------------------------------------------------------------------ draw
    void onResized(int, int h) {
        if (st.expanded && h >= 80) st.expandedH = h;
        repaint(gramsci::LAYER_ALL);
    }

    float headerChipX0() const {
        float x0 = 0.0f;
        const auto chips = sphere::headerViewChips(*const_cast<GrSpatSpeakers*>(this), static_cast<float>(width()));
        const float rightStart = chips.empty() ? static_cast<float>(width()) - 22.0f : chips.front().x - 6.0f;
        const float cw = textWidth(layout, 7.5f) + 10.0f;
        if (rightStart > 90.0f && cw + 55.0f < rightStart) x0 = rightStart - cw;
        return x0;
    }

    float headerChipX1() const {
        const auto chips = sphere::headerViewChips(*const_cast<GrSpatSpeakers*>(this), static_cast<float>(width()));
        const float rightStart = chips.empty() ? static_cast<float>(width()) - 22.0f : chips.front().x - 6.0f;
        const float cw = textWidth(layout, 7.5f) + 10.0f;
        return (rightStart > 90.0f && cw + 55.0f < rightStart) ? rightStart : 0.0f;
    }

    void draw(Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const plane::Layout L = lay();
        const sphere::SphereGeom sg = sphere::makeGeom(L, extent);

        plane::drawFrame(g, W, H, st, !isPlugDataBackend());
        if (!st.expanded) {
            if (L.headerH > 0.0f) {
                float c0 = 0.0f, c1 = 0.0f;
                sphere::drawHeaderWithViews(*this, g, L, st, W, st.label, layout, cam.preset, c0, c1);
            }
            return;
        }

        sphere::drawSphereGrid(g, cam, sg, st, false);

        // Depth-sorted queue containing all speakers + center listener head at camZ = 0
        struct DrawItem {
            int kind;   // 0 = head, 1 = speaker
            int idx;
            float camZ;
            sphere::Vec3f w;
            sphere::Proj pr;
        };
        std::vector<DrawItem> items;
        items.reserve(spk.size() + 1);
        const sphere::Proj centerPr = cam.project(0.0f, 0.0f, 0.0f, sg.cx, sg.cy, sg.unitR, sg.extent);
        if (show_head) items.push_back({0, -1, centerPr.camZ, {}, centerPr});
        for (int i = 0; i < count(); ++i) {
            const auto& s = spk[static_cast<size_t>(i)];
            const sphere::Vec3f w = sphere::toWorld(s.az, s.el, s.r);
            const sphere::Proj pr = cam.project(w.x, w.y, w.z, sg.cx, sg.cy, sg.unitR, sg.extent);
            items.push_back({1, i, pr.camZ, w, pr});
        }
        std::sort(items.begin(), items.end(), [](const DrawItem& a, const DrawItem& b) {
            return a.camZ < b.camZ;
        });

        for (const auto& it : items) {
            if (it.kind == 0) {
                sphere::drawListenerHead(g, cam, sg, st);
            } else {
                const auto& s = spk[static_cast<size_t>(it.idx)];
                const float alpha = 0.45f + 0.55f * it.pr.depth;
                const Color lc = s.imaginary ? st.hl : (it.idx == selected ? st.point : st.text);
                if (show_droplines || show_spokes)
                    sphere::drawDropLine(g, cam, sg, it.w, lc, show_spokes && !s.imaginary, show_droplines, alpha);
                sphere::drawSpeakerMarker(*this, g, st, it.pr, centerPr, s, it.idx,
                                          it.idx == selected, it.idx == hover_idx, 0.0f,
                                          show_labels && (it.idx == selected ||
                                              (sphere::roomForLabels(sg) &&
                                               !sphere::labelHidden(cam, sg, spk, static_cast<size_t>(it.idx)))),
                                          sphere::markerScale(sg));
            }
        }

        sphere::drawSphereGrid(g, cam, sg, st, true);
        sphere::drawCardinalLabels(*this, g, cam, sg, st);
        zoom.draw(*this, g, L, st, extent, kMinExtent, kMaxExtent);

        if (L.headerH > 0.0f) {
            float c0 = 0.0f, c1 = 0.0f;
            sphere::drawHeaderWithViews(*this, g, L, st, W, st.label, layout, cam.preset, c0, c1);
        }
        if (L.barH > 0.0f) drawControlBar(g, L, W);
    }

    void drawControlBar(Graphics& g, const plane::Layout& L, float W) {
        plane::drawBar(g, L, st, W);
        const auto slots = barSlots();
        const Spk3D& s = spk[static_cast<size_t>(selected)];
        for (const auto& slot : slots) {
            switch (slot.id) {
                case BandPrev: plane::barIcon(g, L, slot, "chevron-left", 10.0f, st.barInk); break;
                case Readout:
                    plane::barText(*this, g, L, slot, std::to_string(selected) + "/" + std::to_string(count()), st.barInk);
                    break;
                case BandNext: plane::barIcon(g, L, slot, "chevron-right", 10.0f, st.barInk); break;
                case FieldAz:
                    plane::barText(*this, g, L, slot, "az " + sphere::angleText(s.az),
                                   drag == Drag::FieldAz ? st.hl : st.barInk);
                    break;
                case FieldEl:
                    plane::barText(*this, g, L, slot, "el " + sphere::angleText(s.el),
                                   drag == Drag::FieldEl ? st.hl : st.barInk);
                    break;
                case FieldR:
                    plane::barText(*this, g, L, slot, "r " + plane::number(s.r),
                                   drag == Drag::FieldR ? st.hl : st.barInk);
                    break;
                case FieldCh:
                    plane::barText(*this, g, L, slot,
                                   s.imaginary ? std::string("ch -") : "ch " + std::to_string(effectiveChannel(selected)),
                                   drag == Drag::FieldCh ? st.hl : st.barInk);
                    break;
                case RealImag:
                    plane::barText(*this, g, L, slot, s.imaginary ? "imag" : "real",
                                   s.imaginary ? st.hl : st.point);
                    break;
                case Add: plane::barIcon(g, L, slot, "plus", 10.0f, st.barInk); break;
                case Remove:
                    plane::barIcon(g, L, slot, "minus", 10.0f,
                                   (!s.imaginary && realCount() <= 1) ? st.barInk.withAlpha(0.28f) : st.barInk);
                    break;
                default: break;
            }
        }
    }

    // ------------------------------------------------------------------ Pd messages
    void onBang(int) {
        emitAll();
        t_atom a;
        SETFLOAT(&a, static_cast<t_float>(selected));
        outletAnything(OutInfo, gensym("select"), 1, &a);
    }

    void onFloat(int, float f) { selectSpeaker(static_cast<int>(f), true); }

    // <index> <az> <el> [r]
    void onList(int, int argc, t_atom* argv) { handle("speaker", argc, argv, true); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        handle(s->s_name, argc, argv, true);
    }

    void handle(const std::string& sel, int argc, t_atom* argv, bool output) {
        const auto words = sphere::toAtomValues(argc, argv);
        auto num = [&](int i, float def = 0.0f) {
            return i >= 0 && i < argc && argv[i].a_type == A_FLOAT ? atom_getfloat(&argv[i]) : def;
        };
        auto flag = [&](bool now) { return argc == 0 ? !now : num(0) != 0.0f; };

        if (sel == "set") {
            if (restoringState()) restored_keep_ = true;
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && words[0].raw != "set")
                handle(words[0].raw, argc - 1, argv + 1, false);
            return;
        }
        if (sel == "scene") {
            scene_.setScene(gramsci::atomsToText(argc, argv), hdr.canvas, false);
            return;
        }
        if (sel == "layout" && argc >= 1) {
            const std::string word = sphere::layoutWord(words[0]);
            if (applyLayout(word)) {
                redraw();
                if (output) emitAll();
            } else {
                pd_error(this, "gr.spat.speakers: unknown layout '%s'", word.c_str());
            }
        } else if (sel == "speakers3d") {
            parseSpeakers3D(words);
            redraw();
            if (output) emitAll();
        } else if (sel == "speakers") {
            parseSpeakers2D(words);
            redraw();
            if (output) emitAll();
        } else if (sel == "ring" && argc >= 1) {
            const int n = std::clamp(static_cast<int>(num(0, 4.0f)), 1, 64);
            const float off = argc >= 2 ? num(1) : 0.0f;
            const float el = argc >= 3 ? std::clamp(num(2), -90.0f, 90.0f) : 0.0f;
            replaceSpeakers(sphere::speakerRing(n, off, el), "custom");
            redraw();
            if (output) emitAll();
        } else if (sel == "pairs" && argc >= 1) {
            // rows of two speakers from the front to the back of the room; even channels left, odd ones right
            const float front = argc >= 2 ? num(1) : 30.0f;
            const float back = argc >= 3 ? num(2) : 150.0f;
            const float el = argc >= 4 ? std::clamp(num(3), -90.0f, 90.0f) : 0.0f;
            replaceSpeakers(gramsci::spk::speakerPairs(static_cast<int>(num(0, 2.0f)), front, back, el), "custom");
            redraw();
            if (output) emitAll();
        } else if (sel == "speaker" && argc >= 2) {
            const int i = static_cast<int>(num(0, -1.0f));
            const int real = realCount();
            if (i < 0 || i > real || (i == real && count() >= gramsci::amb::kMaxSpeakers)) {
                pd_error(this, "gr.spat.speakers: there is no real speaker %d", i);
                return;
            }
            const bool added = i == real;
            if (added) spk.insert(spk.begin() + real, Spk3D{});
            if (added && selected >= real && count() > real + 1) ++selected;
            auto& s = spk[static_cast<size_t>(i)];
            const float az = s.az, el = s.el;
            s.az = sphere::wrap180(num(1));
            if (argc >= 3) s.el = std::clamp(num(2), -90.0f, 90.0f);
            if (argc >= 4) s.r = std::clamp(num(3), 0.05f, sphere::kMaxRadius);
            const bool turned = added || s.az != az || s.el != el;
            if (turned) layout = "custom";
            redraw();
            if (!output) return;
            if (added) emitAll();
            else emitMoved(i);
        } else if (sel == "imaginary") {
            if (applyImaginarySpec(words)) {
                redraw();
                if (output) emitAll();
            }
        } else if (sel == "channel" && argc >= 1) {
            // channel [<i>] <ch|auto>: output channel of real speaker i (default: the selected one)
            const int i = argc >= 2 ? static_cast<int>(num(0, -1.0f)) : selected;
            const bool automatic = words[argc - 1].raw == "auto";
            const int ch = automatic ? -1 : static_cast<int>(num(argc - 1));
            if (i < 0 || i >= count() || spk[static_cast<size_t>(i)].imaginary) {
                pd_error(this, "gr.spat.speakers: channel needs a real speaker");
                return;
            }
            setChannel(i, ch, output);
        } else if (sel == "route") {
            if (argc >= 1 && words[0].raw == "auto") {
                for (auto& s : spk) s.channel = -1;
            } else if (argc != realCount()) {
                pd_error(this, "gr.spat.speakers: route takes auto, or one output channel per real speaker");
                return;
            } else {
                for (int i = 0; i < argc; ++i)
                    spk[static_cast<size_t>(i)].channel = std::clamp(static_cast<int>(num(i)), 0, 255);
                layout = "custom";
            }
            redraw();
            if (output) emitAll();
        } else if (sel == "name" && argc >= 1) {
            const int i = static_cast<int>(num(0, -1.0f));
            if (i < 0 || i >= count()) {
                pd_error(this, "gr.spat.speakers: there is no speaker %d", i);
                return;
            }
            spk[static_cast<size_t>(i)].name = gramsci::atomsToText(argc - 1, argv + 1);
            redraw();
        } else if (sel == "add") {
            Spk3D s;
            s.az = argc >= 1 ? num(0) : 0.0f;
            s.el = argc >= 2 ? num(1) : 0.0f;
            s.r = argc >= 3 ? num(2, 1.0f) : 1.0f;
            addSpeaker(argc >= 1 ? s : freeDirection(s), output);
        } else if (sel == "remove") {
            removeSpeaker(argc >= 1 ? static_cast<int>(num(0)) : selected, output);
        } else if (sel == "select" && argc >= 1) {
            selectSpeaker(static_cast<int>(num(0)), output);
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
        } else if (sel == "spokes") {
            show_spokes = flag(show_spokes);
            redraw();
        } else if (sel == "droplines") {
            show_droplines = flag(show_droplines);
            redraw();
        } else if (sel == "head") {
            show_head = flag(show_head);
            redraw();
        } else if (sel == "labels") {
            show_labels = flag(show_labels);
            redraw();
        } else if (sel == "extent" && argc >= 1) {
            extent = std::clamp(num(0, 1.25f), kMinExtent, kMaxExtent);
            redraw();
        } else if (sel == "zoomslider") {
            zoom_slider = flag(zoom_slider);
            zoom.hover = false;
            redraw();
        } else if (sel == "reset") {
            spk = initial_spk;
            layout = initial_layout;
            clampSelection();
            cam.setPreset(sphere::ViewPreset::View3D);
            redraw();
            if (output) emitAll();
        } else if (sel == "dump") {
            emitCamera();
            emitCount();
            emitPositions(OutInfo);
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
            pd_error(this, "gr.spat.speakers: no method for '%s'", sel.c_str());
        }
    }

    // ------------------------------------------------------------------ state & properties
    // speakers and selection: what presets store
    void writeContent(StateWriter& w) {
        if (layout != "custom") {
            w.msg("set", Atoms().s("layout").s(layout));
        } else {
            Atoms sp;
            sp.s("speakers3d");
            for (const auto& s : spk) if (!s.imaginary) sp.f(s.az).f(s.el).f(s.r);
            w.msg("set", sp);
            if (needsRoute()) {
                Atoms route;
                route.s("route");
                for (int c : channels()) route.f(static_cast<float>(c));
                w.msg("set", route);
            }
        }
        w.msg("set", Atoms().s("imaginary").s("clear"));
        for (const auto& s : spk) {
            if (!s.imaginary) continue;
            w.msg("set", Atoms().s("imaginary").f(s.az).f(s.el).f(s.gain));
        }
        for (int i = 0; i < count(); ++i) {
            const std::string& name = spk[static_cast<size_t>(i)].name;
            if (name != defaultName(i)) w.msg("set", Atoms().s("name").f(static_cast<float>(i)).words(name));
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
    void presetOutput() { emitAll(); }
    bool savesProperty(const std::string& m) const {
        return m != "set_speakers3d" && m != "set_select" && m != "set_view";
    }

    std::string propertyArgName(const std::string& m) const {
        if (m == "set_select" || m == "set_channel") return "";
        return m.rfind("set_", 0) == 0 ? m.substr(4) : m;
    }

    void declareProperties(PropertyBuilder& b) {
        if (!b.state) declared_spk = speakerSummary();
        const std::string sc = scene_pending_ ? pending_scene_ : (scene_.scene_name.empty() ? "none" : scene_.scene_name);
        b.section("Speakers");
        b.addText("Speakers (layout or az el r)", "set_speakers3d", declared_spk.c_str());
        b.addInt("Selected speaker", "set_select", selected, 0, gramsci::amb::kMaxSpeakers - 1);
        b.addInt("Output channel of the selected speaker (-1 auto)", "set_channel",
                 selected < count() ? spk[static_cast<size_t>(selected)].channel : -1, -1, 255);
        b.addText("Scene (name or none)", "set_scene", sc.c_str());

        b.section("View");
        b.addText("Label", "set_label", st.label.c_str());
        b.addCombo("View preset", "set_view", static_cast<int>(cam.preset), {"3d", "top", "front", "side"});
        b.addFloat("Extent", "set_extent", extent, kMinExtent, kMaxExtent);
        b.addBool("Zoom slider", "set_zoomslider", zoom_slider);
        b.addBool("Spokes", "set_spokes", show_spokes);
        b.addBool("Drop lines", "set_droplines", show_droplines);
        b.addBool("Listener head", "set_head", show_head);
        b.addBool("Labels", "set_labels", show_labels);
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
        if (m == "speakers3d") {
            const std::string text = gramsci::atomsToText(argc, argv);
            if (text == declared_spk) return;      // an untouched field
            handle("speakers3d", argc, argv, false);
            declared_spk = text;
            clock_delay(output_clock, 0.0);
        } else if (m == "view") {
            static const char* const kViews[4] = {"3d", "top", "front", "side"};
            const int idx = gramsci::choiceIndex(argc, argv, {"3d", "top", "front", "side"},
                                                 static_cast<int>(cam.preset));
            t_atom a;
            SETSYMBOL(&a, gensym(kViews[idx]));
            handle("view", 1, &a, false);
        } else if (m == "scene") {
            const std::string txt = gramsci::atomsToText(argc, argv);
            const std::string cur = scene_.scene_name.empty() ? "none" : scene_.scene_name;
            if (restoringState()) {
                scene_pending_ = false;
                scene_.setScene(txt, hdr.canvas, false);
            } else if (txt != cur) {
                pending_scene_ = txt;
                scene_pending_ = true;
                clock_delay(output_clock, 0.0);
            }
        } else {
            handle(m, argc, argv, false);
        }
    }

    static void loadbangMethod(GrSpatSpeakers* self, t_floatarg action) {
        if (static_cast<int>(action) != 0) return;
        gramsci::StateLock lk(self->stateMutex());
        self->onBang(0);
    }
};

extern "C" void setup_gr0x2espat0x2espeakers(void) {
    GrSpatSpeakers::registerClass("gr.spat.speakers");
    class_addmethod(GrSpatSpeakers::pdClass(), reinterpret_cast<t_method>(&GrSpatSpeakers::loadbangMethod),
                    gensym("loadbang"), A_DEFFLOAT, 0);
}
