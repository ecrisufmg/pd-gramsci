/**
 * @file gr_phys_box.h
 * @brief Shared base of the gr.phys.* objects: a compact box with the name and a one-line summary,
 *        and the properties panel (declared by each object in declareProperties).
 *
 * The derived class provides: kName, summary(char*, size_t) -> writes the text shown after the name,
 * kSummarySample (the longest text, to size the box) and setParam(key, argc, argv), the single entry
 * for messages, attributes restored with the patch and the panel fields.
 */

#pragma once

#include "gramsci.hpp"
#include "gr_controls.h"
#include "gr_keymon.h"
#include "gr_material.h"
#include "gr_numedit.h"
#include "gr_phys.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#endif

namespace gramsci {
namespace phys {

inline double clampd(double v, double lo, double hi) {
    if (!(v > lo)) return lo;           // also NaN
    return v > hi ? hi : v;
}

// The `stiff` control of the waveguide strings (an allpass chain) that best matches the
// inharmonicity B of a real string, judged at its eighth partial
inline double stiffForInharmonicity(double B, double freq, double sr) {
    if (!(B > 0.0) || freq <= 0.0 || sr <= 0.0) return 0.0;
    const int n = static_cast<int>(clampd(0.3 * sr / freq, 2.0, 8.0));
    const double target = std::sqrt((1.0 + B * n * n) / (1.0 + B));
    auto stretch = [&](double stiff) {
        DispersionAllpass a;
        a.setStiffness(stiff);
        const double period = sr / freq;
        const double base = period - a.phaseDelayAt(freq, sr);
        double f = n * freq;
        for (int i = 0; i < 12; ++i) f = n * sr / (base + a.phaseDelayAt(f, sr));
        return f / (n * freq);
    };
    double lo = 0.0, hi = 1.0;
    if (stretch(hi) <= target) return hi;
    for (int i = 0; i < 24; ++i) {
        const double mid = 0.5 * (lo + hi);
        (stretch(mid) < target ? lo : hi) = mid;
    }
    return 0.5 * (lo + hi);
}

// A string described by its dimensions. With length > 0 the frequency and the stiffness follow
// from them; a freq message sets length back to 0.
struct StringDimensions {
    double length = 0.0;        // m, 0 = the frequency is given in Hz
    double diameter_mm = 0.7;
    double tension = 70.0;      // N
    int material = 0;           // steel

    // true when the message was about the dimensions
    bool set(t_object* owner, const char* obj, const std::string& key, int argc, t_atom* argv) {
        if (argc < 1) return false;
        const bool num = argv[0].a_type == A_FLOAT;
        const double v = num ? static_cast<double>(atom_getfloat(argv)) : 0.0;
        if (key == "length") length = v <= 0.0 ? 0.0 : clampd(v, 0.01, 30.0);
        else if (key == "diameter") diameter_mm = clampd(v, 0.01, 20.0);
        else if (key == "tension") tension = clampd(v, 0.1, 5000.0);
        else if (key == "material") {
            const int i = num ? static_cast<int>(clampd(v, 0.0, materials().size() - 1.0))
                              : materialIndex(atom_getsymbol(argv)->s_name);
            if (i < 0) pd_error(owner, "%s: unknown material", obj);
            else material = i;
        } else return false;
        return true;
    }

    void apply(double& freq, double& stiff, double sr) const {
        if (length <= 0.0) return;
        const auto& m = materials()[material];
        const double d = diameter_mm * 0.001;
        freq = clampd(stringFreq(length, tension, d, m), 15.0, 8000.0);
        stiff = stiffForInharmonicity(stringInharmonicity(length, tension, d, m), freq, sr);
    }

    template <class B>
    void properties(B& b) const {
        std::vector<const char*> names;
        for (const auto& m : materials()) names.push_back(m.name);
        b.section("Dimensions");
        b.addFloat("Length in metres (0 = use the frequency)", "length", static_cast<float>(length), 0.0f, 30.0f);
        b.addFloat("Diameter (mm)", "diameter", static_cast<float>(diameter_mm), 0.01f, 20.0f);
        b.addFloat("Tension (N)", "tension", static_cast<float>(tension), 0.1f, 5000.0f);
        b.addCombo("Material", "material", material, names);
    }
};

template <class D>
class Box : public gramsci::Object<D> {
public:
    static constexpr bool isGraphicalByDefault() { return true; }
    // the creation arguments (and the panel fields) are kept in the box text
    static constexpr bool usesArgumentLine() { return true; }

    static constexpr float kHeadH = 22.0f;
    static constexpr float kRowH = 19.0f;
    static constexpr float kMenuItemH = 17.0f;

    struct UiParam {
        std::string kind;   // float, int, bool, combo
        std::string label;
        std::string key;
        float val = 0.0f;
        float mn = 0.0f, mx = 1.0f;
        std::vector<std::string> opts;
    };

    struct KeyReceiver {
        t_pd pd;
        Box* owner;
        bool is_name;
    };

    gramsci::Color c_header, c_border, c_text, c_dim, c_accent, c_well, c_pop, c_accent_ink;
    gramsci::controls::Ink ink_{};
    std::vector<UiParam> ui_params_;
    int drag_param_ = -1;
    int menu_param_ = -1;
    bool menu_grown_ = false;
    float base_w_ = 0.0f, base_h_ = 0.0f;

    gramsci::NumEdit num_;
    int num_param_ = -1;
    bool num_typing_ = false;
    bool shift_key_ = false, alt_key_ = false, command_key_ = false;
    bool keymon_on_ = false;
    t_clock* key_clock_ = nullptr;
    KeyReceiver* key_rx_ = nullptr;
    KeyReceiver* keyname_rx_ = nullptr;

    ~Box() {
        stopKeys();
        if (key_clock_) clock_free(key_clock_);
        if (key_rx_) { pd_unbind(&key_rx_->pd, gensym("#key")); pd_free(&key_rx_->pd); }
        if (keyname_rx_) { pd_unbind(&keyname_rx_->pd, gensym("#keyname")); pd_free(&keyname_rx_->pd); }
    }

    static t_class* keyReceiverClass() {
        static t_class* cls = nullptr;
        if (!cls) {
            cls = class_new(gensym("gr.phys.key.proxy"), nullptr, nullptr, sizeof(KeyReceiver), CLASS_PD, A_NULL);
            class_addanything(cls, reinterpret_cast<t_method>(&Box::onKeyProxyAny));
            class_addfloat(cls, reinterpret_cast<t_method>(&Box::onKeyProxyFloat));
        }
        return cls;
    }

    static void onKeyProxyAny(KeyReceiver* r, t_symbol*, int argc, t_atom* argv) {
        if (!r || !r->owner) return;
        gramsci::StateLock lk(r->owner->stateMutex());
        r->owner->handlePdKey(r->is_name, argc, argv);
    }

    static void onKeyProxyFloat(KeyReceiver* r, t_floatarg f) {
        t_atom a;
        SETFLOAT(&a, f);
        onKeyProxyAny(r, &s_float, 1, &a);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        c_header = t.surface;
        c_border = t.border;
        c_text = t.text;
        c_dim = t.textDim;
        c_accent = t.accent;
        c_well = t.well;
        c_pop = t.surface2;
        c_accent_ink = gramsci::theme::contrastInk(t.accent);
        ink_ = gramsci::controls::inkFrom(t);
    }

    void refreshUiParams() {
        ui_params_.clear();
        if (!this->hasGui()) return;
        std::string buf;
        typename gramsci::Object<D>::PropertyBuilder b;
        b.collect = &buf;
        static_cast<D*>(this)->declareProperties(b);
        size_t pos = 0;
        while (pos < buf.size()) {
            size_t end = buf.find('^', pos);
            if (end == std::string::npos) end = buf.size();
            const std::string rec = buf.substr(pos, end - pos);
            pos = end + 1;
            std::vector<std::string> f;
            size_t p0 = 0;
            for (int k = 0; k < 6; ++k) {
                size_t p1 = rec.find('~', p0);
                if (p1 == std::string::npos) { f.push_back(rec.substr(p0)); p0 = rec.size(); break; }
                f.push_back(rec.substr(p0, p1 - p0));
                p0 = p1 + 1;
            }
            if (f.size() < 7) f.push_back(p0 < rec.size() ? rec.substr(p0) : "");
            if (f.size() < 4) continue;
            const std::string& kind = f[0];
            const std::string& label = f[1];
            const std::string& key = f[2];
            if (kind == "section" || kind == "info" || key == "theme" || key.empty()) continue;
            if (kind != "float" && kind != "int" && kind != "bool" && kind != "combo") continue;
            UiParam up;
            up.kind = kind;
            up.label = label;
            up.key = key;
            up.val = std::strtof(f[3].c_str(), nullptr);
            up.mn = f.size() > 4 ? std::strtof(f[4].c_str(), nullptr) : 0.0f;
            up.mx = f.size() > 5 ? std::strtof(f[5].c_str(), nullptr) : 1.0f;
            if (kind == "combo" && f.size() > 6 && !f[6].empty()) {
                size_t op = 0;
                while (op < f[6].size()) {
                    size_t on = f[6].find('`', op);
                    if (on == std::string::npos) on = f[6].size();
                    up.opts.push_back(f[6].substr(op, on - op));
                    op = on + 1;
                }
            }
            ui_params_.push_back(std::move(up));
        }
    }

    // theme and size: only active when @ui 1 / @gui 1 is specified
    void boxSetup(const gramsci::ArgParser& p) {
        this->useTheme(p);
        if (!this->hasGui()) return;
        refreshUiParams();
        this->setResizable(true, 180, 36, false);
        const float defW = std::max(240.0f, this->textWidth(D::kName, 9.0f) + 120.0f);
        const float defH = kHeadH + (ui_params_.empty() ? 16.0f : static_cast<float>(ui_params_.size()) * kRowH + 6.0f);
        this->setSize(p.getFloat("width w", defW), p.getFloat("height h", defH));
        key_clock_ = clock_new(this, reinterpret_cast<t_method>(&Box::onKeyPoll));
        auto bindKey = [&](const char* sym, bool is_name) -> KeyReceiver* {
            auto* r = reinterpret_cast<KeyReceiver*>(pd_new(keyReceiverClass()));
            r->owner = this;
            r->is_name = is_name;
            pd_bind(&r->pd, gensym(sym));
            return r;
        };
        key_rx_ = bindKey("#key", false);
        keyname_rx_ = bindKey("#keyname", true);
    }

    // The outlets (signal ones, then control ones) and the main inlet; add the other inlets with
    // addSignalInlet() / addMessageInlet(), in the order they appear on the box.
    void portsInit(int sigOuts, int ctlOuts = 0) {
        this->createDspOutlets(sigOuts, ctlOuts);
        this->hdr.inlets = 1;
    }

    // Reads the creation arguments the way the objects always did: what comes before the first @attribute is
    // positional (pos(k, atom): k counts the numbers, -1 for a symbol), then every @attribute goes to
    // attr(key, argc, argv).
    template <class P, class A>
    void parseCreation(P&& pos, A&& attr) {
        auto& a = this->creationAtoms();
        const int n = static_cast<int>(a.size());
        auto isAttr = [&](int i) {
            return a[static_cast<size_t>(i)].a_type == A_SYMBOL && a[static_cast<size_t>(i)].a_w.w_symbol->s_name[0] == '@';
        };
        int i = 0, k = 0;
        while (i < n && !isAttr(i)) {
            const bool num = a[static_cast<size_t>(i)].a_type == A_FLOAT;
            pos(num ? k++ : -1, a[static_cast<size_t>(i)]);
            ++i;
        }
        while (i < n) {
            if (!isAttr(i)) { ++i; continue; }
            std::string key = a[static_cast<size_t>(i)].a_w.w_symbol->s_name + 1;
            for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            int j = i + 1;
            while (j < n && !isAttr(j)) ++j;
            attr(key, j - (i + 1), a.data() + i + 1);
            i = j;
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        std::string key = s ? s->s_name : "";
        if (!key.empty() && key[0] == '@') key.erase(0, 1);
        for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!static_cast<D*>(this)->setParam(key, argc, argv))
            pd_error(&this->hdr.pd, "%s: unknown message '%s'", D::kName, key.c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(this->stateMutex());
        static_cast<D*>(this)->setParam(method, argc, argv);
    }

    void drawAcousticIcon(gramsci::Graphics& g, float x, float cy, float size) const {
        const std::string n(D::kName);
        const float y0 = cy - size * 0.5f;
        const float s = size / 14.0f;
        g.setColor(c_accent);
        if (n.find("mallet") != std::string::npos || n.find("hammer") != std::string::npos) {
            g.drawLine(x + 2 * s, y0 + 11 * s, x + 8 * s, y0 + 5 * s, 1.5f);
            g.fillRoundedRect(x + 6.5f * s, y0 + 2 * s, 5.5f * s, 4.0f * s, 1.8f * s);
        } else if (n.find("pluck") != std::string::npos || n.find("plectrum") != std::string::npos) {
            gramsci::Path p;
            p.moveTo(x + 3 * s, y0 + 2.5f * s);
            p.lineTo(x + 11 * s, y0 + 2.5f * s);
            p.lineTo(x + 7 * s, y0 + 11.5f * s);
            p.close();
            g.fillPathSmooth(p);
        } else if (n.find("grain") != std::string::npos || n.find("noise") != std::string::npos) {
            for (auto [dx, dy] : std::array<std::pair<float, float>, 5>{{{3, 4}, {7, 3}, {10, 6}, {5, 9}, {9, 10}}})
                g.fillRoundedRect(x + dx * s, y0 + dy * s, 2.2f * s, 2.2f * s, 1.1f * s);
        } else if (n.find("string") != std::string::npos || n.find("bow") != std::string::npos) {
            g.drawLine(x + 1.5f * s, cy, x + 12.5f * s, cy, 1.3f);
            g.drawLine(x + 1.5f * s, cy, x + 7 * s, cy - 3.5f * s, 1.2f);
            g.drawLine(x + 7 * s, cy - 3.5f * s, x + 12.5f * s, cy, 1.2f);
            if (n.find("bow") != std::string::npos)
                g.drawLine(x + 4 * s, y0 + 2 * s, x + 10 * s, y0 + 12 * s, 1.4f);
        } else if (n.find("bore") != std::string::npos || n.find("flute") != std::string::npos ||
                   n.find("jet") != std::string::npos || n.find("reed") != std::string::npos ||
                   n.find("lip") != std::string::npos || n.find("tonehole") != std::string::npos ||
                   n.find("valve") != std::string::npos) {
            g.strokeRoundedRect(x + 1.5f * s, cy - 3.0f * s, 11 * s, 6.0f * s, 2.0f * s, 1.3f);
            for (float hx : {5.5f, 8.2f, 10.5f})
                g.fillRoundedRect(x + hx * s, cy - 1.0f * s, 1.8f * s, 1.8f * s, 0.9f * s);
        } else if (n.find("plate") != std::string::npos || n.find("modal") != std::string::npos ||
                   n.find("bar") != std::string::npos) {
            g.strokeRoundedRect(x + 2 * s, y0 + 2 * s, 10 * s, 10 * s, 1.5f * s, 1.3f);
            g.drawLine(x + 3 * s, cy, x + 11 * s, cy, 1.0f);
            g.drawLine(x + 7 * s, y0 + 3 * s, x + 7 * s, y0 + 11 * s, 1.0f);
        } else if (n.find("cavity") != std::string::npos || n.find("fdn") != std::string::npos) {
            g.strokeRoundedRect(x + 2.5f * s, y0 + 4 * s, 9 * s, 8 * s, 3.0f * s, 1.3f);
            g.drawLine(x + 5.5f * s, y0 + 2 * s, x + 5.5f * s, y0 + 4 * s, 1.3f);
            g.drawLine(x + 8.5f * s, y0 + 2 * s, x + 8.5f * s, y0 + 4 * s, 1.3f);
        } else if (n.find("mute") != std::string::npos || n.find("prep") != std::string::npos) {
            g.drawLine(x + 1.5f * s, cy + 2 * s, x + 12.5f * s, cy + 2 * s, 1.3f);
            g.fillRoundedRect(x + 4.5f * s, y0 + 3.0f * s, 5.0f * s, 5.5f * s, 1.5f * s);
        } else if (n.find("rad") != std::string::npos || n.find("pickup") != std::string::npos ||
                   n.find("driver") != std::string::npos) {
            g.fillRoundedRect(x + 2 * s, cy - 2.5f * s, 3.5f * s, 5.0f * s, 1.0f * s);
            g.drawLine(x + 7 * s, cy - 3 * s, x + 9 * s, cy, 1.2f);
            g.drawLine(x + 9 * s, cy, x + 7 * s, cy + 3 * s, 1.2f);
            g.drawLine(x + 10 * s, cy - 4.5f * s, x + 12.5f * s, cy, 1.2f);
            g.drawLine(x + 12.5f * s, cy, x + 10 * s, cy + 4.5f * s, 1.2f);
        } else if (n.find("mass") != std::string::npos || n.find("spring") != std::string::npos ||
                   n.find("damper") != std::string::npos || n.find("prim") != std::string::npos) {
            g.drawLine(x + 1.5f * s, cy, x + 4 * s, cy - 3 * s, 1.2f);
            g.drawLine(x + 4 * s, cy - 3 * s, x + 7 * s, cy + 3 * s, 1.2f);
            g.drawLine(x + 7 * s, cy + 3 * s, x + 10 * s, cy - 3 * s, 1.2f);
            g.drawLine(x + 10 * s, cy - 3 * s, x + 12.5f * s, cy, 1.2f);
        } else {
            g.fillRoundedRect(x + 2 * s, cy - 3 * s, 4 * s, 6 * s, 1.5f * s);
            g.drawLine(x + 6 * s, cy, x + 8.5f * s, cy, 1.2f);
            g.strokeRoundedRect(x + 8.5f * s, cy - 3 * s, 4 * s, 6 * s, 1.5f * s, 1.2f);
        }
    }

    float boxBaseW() const { return menu_grown_ ? base_w_ : static_cast<float>(this->width()); }
    float boxBaseH() const { return menu_grown_ ? base_h_ : static_cast<float>(this->height()); }
    float ctrlLeft() const { return std::max(90.0f, boxBaseW() * 0.44f); }
    float ctrlWidth() const { return std::max(40.0f, boxBaseW() - ctrlLeft() - 8.0f); }
    float numBoxWidth(float cw) const { return std::min(48.0f, std::max(32.0f, cw * 0.36f)); }
    float sliderWidth(float cw) const { return std::max(16.0f, cw - numBoxWidth(cw) - 4.0f); }

    void setParamFloat(size_t idx, float v) {
        if (idx >= ui_params_.size()) return;
        UiParam& up = ui_params_[idx];
        if (up.kind == "combo" && !up.opts.empty()) {
            up.val = static_cast<float>(std::clamp(static_cast<int>(std::round(v)), 0, static_cast<int>(up.opts.size()) - 1));
        } else if (up.kind == "bool") {
            up.val = v != 0.0f ? 1.0f : 0.0f;
        } else {
            up.val = std::clamp(v, std::min(up.mn, up.mx), std::max(up.mn, up.mx));
            if (up.kind == "int") up.val = std::round(up.val);
        }
        t_atom a;
        SETFLOAT(&a, up.val);
        gramsci::StateLock lk(this->stateMutex());
        static_cast<D*>(this)->setParam(up.key, 1, &a);
        this->repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ combo menu
    float menuWidth() const {
        if (menu_param_ < 0 || menu_param_ >= static_cast<int>(ui_params_.size())) return 60.0f;
        float w = std::max(60.0f, ctrlWidth());
        for (const auto& o : ui_params_[static_cast<size_t>(menu_param_)].opts)
            w = std::max(w, this->textWidth(o, 8.0f) + 20.0f);
        return std::ceil(w);
    }

    float menuHeight() const {
        if (menu_param_ < 0 || menu_param_ >= static_cast<int>(ui_params_.size())) return 0.0f;
        return kMenuItemH * static_cast<float>(ui_params_[static_cast<size_t>(menu_param_)].opts.size()) + 6.0f;
    }

    float menuTop() const {
        return kHeadH + 3.0f + static_cast<float>(menu_param_) * kRowH + 17.0f;
    }

    void openMenu(int idx) {
        endNumber(true);
        menu_param_ = idx;
        base_w_ = static_cast<float>(this->width());
        base_h_ = static_cast<float>(this->height());
        const float cx = ctrlLeft(), mt = menuTop(), mw = menuWidth(), mh = menuHeight();
        if (this->overlaySupported()) {
            this->setOverlay(true, static_cast<int>(cx) + this->captionLeft(), static_cast<int>(mt) + this->captionTop(),
                             static_cast<int>(mw), static_cast<int>(mh) + 1);
            this->raiseSelf();
        } else if (mt + mh > base_h_ || cx + mw > base_w_) {
            menu_grown_ = true;
            this->setSize(std::max(base_w_, cx + mw), std::max(base_h_, mt + mh));
        }
        this->repaint(gramsci::LAYER_ALL);
    }

    void closeMenu() {
        if (menu_param_ < 0) return;
        menu_param_ = -1;
        if (this->overlaySupported()) this->setOverlay(false, 0, 0, 1, 1);
        else if (menu_grown_) this->setSize(base_w_, base_h_);
        menu_grown_ = false;
        this->repaint(gramsci::LAYER_ALL);
    }

    void pressMenu(float x, float y) {
        if (this->overlaySupported()) {
            x -= static_cast<float>(this->captionLeft());
            y -= static_cast<float>(this->captionTop());
        }
        const int idx = menu_param_;
        const float px = ctrlLeft(), top = menuTop();
        const bool inside = x >= px && x <= px + menuWidth() && y >= top && y < top + menuHeight();
        const int k = static_cast<int>((y - top - 3.0f) / kMenuItemH);
        closeMenu();
        if (inside && idx >= 0 && idx < static_cast<int>(ui_params_.size())) {
            const auto& opts = ui_params_[static_cast<size_t>(idx)].opts;
            if (k >= 0 && k < static_cast<int>(opts.size()))
                setParamFloat(static_cast<size_t>(idx), static_cast<float>(k));
        }
    }

    void drawMenu(gramsci::Graphics& g) const {
        if (menu_param_ < 0 || menu_param_ >= static_cast<int>(ui_params_.size())) return;
        const UiParam& up = ui_params_[static_cast<size_t>(menu_param_)];
        const float x = ctrlLeft(), y = menuTop(), w = menuWidth(), h = menuHeight();
        g.setColor(c_pop);
        g.fillRoundedRect(x, y, w, h, 5.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, 5.0f, 1.0f);
        for (size_t k = 0; k < up.opts.size(); ++k) {
            const float iy = y + 3.0f + kMenuItemH * static_cast<float>(k);
            const bool sel = static_cast<int>(k) == static_cast<int>(up.val);
            if (sel) {
                g.setColor(c_accent);
                g.fillRoundedRect(x + 3.0f, iy, w - 6.0f, kMenuItemH, 3.0f);
            }
            g.setColor(sel ? c_accent_ink : c_text);
            this->drawTextCY(g, up.opts[k], x + 9.0f, iy + kMenuItemH * 0.5f, w - 14.0f, 8.0f);
        }
    }

    void drawOverlay(gramsci::Graphics& g) {
        if (menu_param_ < 0) return;
        g.translate(-ctrlLeft(), -menuTop());
        drawMenu(g);
    }

    // ------------------------------------------------------------------ number editing
    static std::string formatParamValue(const UiParam& up) {
        char vbuf[32];
        const double dv = static_cast<double>(up.val);
        const double av = std::fabs(dv);
        if (up.kind == "int" || av >= 100.0 || std::fabs(dv - std::round(dv)) < 1e-4) {
            std::snprintf(vbuf, sizeof vbuf, "%.0f", dv);
        } else if (av >= 10.0) {
            std::snprintf(vbuf, sizeof vbuf, "%.1f", dv);
        } else {
            std::snprintf(vbuf, sizeof vbuf, "%.2f", dv);
            size_t len = std::strlen(vbuf);
            while (len > 0 && vbuf[len - 1] == '0') vbuf[--len] = '\0';
            if (len > 0 && vbuf[len - 1] == '.') vbuf[--len] = '\0';
        }
        return vbuf;
    }

    void startKeys() {
        stopKeys();
        if (this->needsKeyCapture() && gr_keymon::start(false)) {
            keymon_on_ = true;
            if (key_clock_) clock_delay(key_clock_, 15.0);
        }
    }

    void stopKeys() {
        if (!keymon_on_) return;
        keymon_on_ = false;
        gr_keymon::stop();
        if (key_clock_) clock_unset(key_clock_);
    }

    static void onKeyPoll(Box* self) {
        gramsci::StateLock lk(self->stateMutex());
        int code = 0;
        while (self->keymon_on_ && gr_keymon::pop(code)) self->numberKey(code);
        if (self->keymon_on_ && self->key_clock_) clock_delay(self->key_clock_, 15.0);
    }

    void heldModifiers(bool& shift, bool& alt, bool& command) const {
        shift = shift_key_;
        alt = alt_key_;
        command = command_key_;
#ifdef __APPLE__
        const CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
        shift = shift || (flags & kCGEventFlagMaskShift);
        alt = alt || (flags & kCGEventFlagMaskAlternate);
        command = command || (flags & (kCGEventFlagMaskCommand | kCGEventFlagMaskControl));
#endif
    }

    void handlePdKey(bool is_name, int argc, t_atom* argv) {
        if (is_name && argc >= 2 && argv[1].a_type == A_SYMBOL) {
            const bool down = atom_getfloat(argv) != 0.0f;
            const std::string n = argv[1].a_w.w_symbol->s_name;
            if (n == "Shift_L" || n == "Shift_R") shift_key_ = down;
            else if (n == "Alt_L" || n == "Alt_R" || n == "Option_L" || n == "Option_R") alt_key_ = down;
            else if (n == "Control_L" || n == "Control_R" || n == "Command_L" || n == "Command_R") command_key_ = down;
            else if (down && !keymon_on_ && num_typing_) {
                static const char* const names[] = {"Left", "Right", "Up", "Down", "Home", "End"};
                for (int k = 0; k < 6; ++k)
                    if (n == names[k]) { numberKey(-1 - k); return; }
            }
        } else if (!is_name && !keymon_on_ && argc >= 1 && argv[0].a_type == A_FLOAT && num_typing_) {
            numberKey(static_cast<int>(atom_getfloat(argv)));
        }
    }

    void startNumber(int idx) {
        if (idx < 0 || idx >= static_cast<int>(ui_params_.size())) return;
        const UiParam& up = ui_params_[static_cast<size_t>(idx)];
        num_ = gramsci::NumEdit{};
        num_.min_val = std::min(up.mn, up.mx);
        num_.max_val = std::max(up.mn, up.mx);
        num_.value = up.val;
        if (up.kind == "int") {
            num_.quantize = 2;
            num_.decimals = 0;
        }
        num_param_ = idx;
        num_typing_ = true;
        num_.beginTyping();
        startKeys();
        this->repaint(gramsci::LAYER_MAIN);
    }

    void endNumber(bool keep) {
        if (!num_typing_) return;
        const int idx = num_param_;
        num_typing_ = false;
        num_param_ = -1;
        stopKeys();
        if (keep && idx >= 0 && idx < static_cast<int>(ui_params_.size()) && num_.commit()) {
            this->beginEdit();
            setParamFloat(static_cast<size_t>(idx), num_.outValue());
        }
        this->repaint(gramsci::LAYER_MAIN);
    }

    void numberKey(int code) {
        if (!num_typing_) return;
        using namespace gr_keymon;
        bool shift, alt, command;
        heldModifiers(shift, alt, command);
        if (code == 10 || code == 13) return endNumber(true);
        if (code == 27) return endNumber(false);
        if (code == Click) return endNumber(true);
        if (code == 8 || code == 127) num_.backspace();
        else if (code == Left) num_.moveCaret("Left", command);
        else if (code == Right) num_.moveCaret("Right", command);
        else if (code == Home) num_.moveCaret("Home", command);
        else if (code == End) num_.moveCaret("End", command);
        else if (code == Up || code == Down) {
            num_.step(code == Up ? 1 : -1, shift, alt);
            if (num_param_ >= 0 && num_param_ < static_cast<int>(ui_params_.size())) {
                this->beginEdit();
                setParamFloat(static_cast<size_t>(num_param_), num_.outValue());
            }
        } else if (code > 0 && code < 128 && std::strchr("0123456789.-eE", code)) {
            num_.typeChar(static_cast<char>(code));
        }
        this->repaint(gramsci::LAYER_MAIN);
    }

    void mousePressed(float x, float y, int /*btn*/, int /*mods*/) {
        if (!this->hasGui() || (this->canvas() && this->canvas()->gl_edit)) return;
        if (menu_param_ >= 0) return pressMenu(x, y);
        if (y < kHeadH) { endNumber(true); return; }
        const int idx = static_cast<int>((y - kHeadH) / kRowH);
        if (idx < 0 || idx >= static_cast<int>(ui_params_.size())) { endNumber(true); return; }
        const float cx = ctrlLeft();
        const float cw = ctrlWidth();
        if (x < cx) { endNumber(true); return; }
        UiParam& up = ui_params_[static_cast<size_t>(idx)];
        if (up.kind == "combo" && !up.opts.empty()) {
            openMenu(idx);
        } else if (up.kind == "bool") {
            endNumber(true);
            setParamFloat(static_cast<size_t>(idx), up.val != 0.0f ? 0.0f : 1.0f);
        } else {
            const float sw = sliderWidth(cw);
            const float nx = cx + sw + 4.0f;
            if (x >= nx) {
                if (num_typing_ && num_param_ == idx) return;
                endNumber(true);
                startNumber(idx);
            } else {
                endNumber(true);
                drag_param_ = idx;
                const float t = std::clamp((x - cx) / sw, 0.0f, 1.0f);
                setParamFloat(static_cast<size_t>(idx), up.mn + t * (up.mx - up.mn));
            }
        }
    }

    void mouseDragged(float x, float /*y*/, float, float, int /*mods*/) {
        if (!this->hasGui() || menu_param_ >= 0 || drag_param_ < 0 || drag_param_ >= static_cast<int>(ui_params_.size())) return;
        const float cx = ctrlLeft();
        const float sw = sliderWidth(ctrlWidth());
        const UiParam& up = ui_params_[static_cast<size_t>(drag_param_)];
        const float t = std::clamp((x - cx) / sw, 0.0f, 1.0f);
        setParamFloat(static_cast<size_t>(drag_param_), up.mn + t * (up.mx - up.mn));
    }

    void mouseReleased(float, float, int) { drag_param_ = -1; }

    void draw(gramsci::Graphics& g) {
        if (!this->hasGui()) return;
        refreshUiParams();
        const float W = boxBaseW(), H = boxBaseH();
        g.setColor(c_header);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 5.0f);
        if (!this->isPlugDataBackend()) {
            g.setColor(c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 5.0f, 1.0f);
        }
        // Header with acoustic icon + object name
        drawAcousticIcon(g, 7.0f, kHeadH * 0.5f, 14.0f);
        this->drawObjectName(g, D::kName, 26.0f, kHeadH * 0.5f, 8.8f, c_text, c_header);
        g.setColor(c_border.withAlpha(0.6f));
        g.drawLine(4.0f, kHeadH, W - 4.0f, kHeadH, 1.0f);

        // Internal UI controls for each declared parameter
        const float ctrlX = ctrlLeft();
        const float ctrlW = ctrlWidth();
        const float sw = sliderWidth(ctrlW);
        const float nw = numBoxWidth(ctrlW);
        const float nx = ctrlX + sw + 4.0f;
        for (size_t i = 0; i < ui_params_.size(); ++i) {
            const float ry = kHeadH + 3.0f + static_cast<float>(i) * kRowH;
            if (ry + kRowH > H + 2.0f) break;
            const float cy = ry + kRowH * 0.5f;
            const UiParam& up = ui_params_[i];
            g.setColor(c_dim);
            this->drawTextCY(g, up.label, 8.0f, cy, ctrlX - 12.0f, 8.0f);
            if (up.kind == "combo" && !up.opts.empty()) {
                const int oi = std::clamp(static_cast<int>(up.val), 0, static_cast<int>(up.opts.size()) - 1);
                g.setColor(c_well);
                g.fillRoundedRect(ctrlX, cy - 7.0f, ctrlW, 14.0f, 3.0f);
                g.setColor(c_accent);
                this->drawTextCY(g, up.opts[static_cast<size_t>(oi)], ctrlX + 6.0f, cy, ctrlW - 20.0f, 8.0f);
                gramsci::controls::chevron(g, ctrlX + ctrlW - 9.0f, cy, ink_);
            } else if (up.kind == "bool") {
                gramsci::controls::check(g, ctrlX, cy - 7.0f, 14.0f, up.val != 0.0f, ink_);
            } else {
                const float span = up.mx - up.mn;
                const float t = span != 0.0f ? std::clamp((up.val - up.mn) / span, 0.0f, 1.0f) : 0.0f;
                g.setColor(c_well);
                g.fillRoundedRect(ctrlX, cy - 6.0f, sw, 12.0f, 3.0f);
                if (t > 0.01f) {
                    g.setColor(c_accent.withAlpha(0.75f));
                    g.fillRoundedRect(ctrlX, cy - 6.0f, std::max(4.0f, sw * t), 12.0f, 3.0f);
                }

                const bool typing = num_typing_ && num_param_ == static_cast<int>(i);
                g.setColor(c_well);
                g.fillRoundedRect(nx, cy - 7.0f, nw, 14.0f, 2.5f);
                g.setColor(typing ? c_accent : c_border);
                g.strokeRoundedRect(nx, cy - 7.0f, nw, 14.0f, 2.5f, 1.0f);

                const std::string tstr = typing ? num_.buffer : formatParamValue(up);
                if (typing) {
                    const int hl = (num_.replace_on_type || num_.caret >= static_cast<int>(tstr.size())) ? -1 : num_.caret;
                    float tx = nx + 3.0f;
                    size_t first = 0;
                    while (static_cast<int>(first) < num_.caret &&
                           this->textWidth(tstr.substr(first, static_cast<size_t>(num_.caret) - first + 1), 7.8f) > nw - 8.0f)
                        ++first;
                    for (size_t c = first; c < tstr.size(); ++c) {
                        const std::string one = tstr.substr(c, 1);
                        const float cw_char = this->textWidth(one, 7.8f);
                        if (tx + cw_char > nx + nw - 2.0f) break;
                        const bool lit = static_cast<int>(c) == hl || num_.replace_on_type;
                        if (lit) {
                            g.setColor(c_accent);
                            g.fillRect(tx, cy - 5.5f, cw_char, 11.0f);
                        }
                        g.setColor(lit ? c_accent_ink : c_text);
                        this->drawTextCY(g, one, tx, cy, cw_char + 3.0f, 7.8f);
                        tx += cw_char;
                    }
                    if (!num_.replace_on_type && num_.caret >= static_cast<int>(tstr.size())) {
                        g.setColor(c_accent);
                        g.fillRect(tx, cy - 5.5f, std::min(4.0f, nx + nw - tx - 2.0f), 11.0f);
                    }
                } else {
                    g.setColor(c_text);
                    this->drawTextCY(g, tstr, nx + 3.0f, cy, nw - 6.0f, 7.8f);
                }
            }
        }
        if (menu_param_ >= 0 && !this->overlaySupported()) drawMenu(g);
    }
};

}  // namespace phys
}  // namespace gramsci
