/**
 * @file gr_dec_box.h
 * @brief Shared box of the Ambisonics decoders: header with the name, a summary and a mute button, and a
 *        small meter per output channel. Muting fades out and then skips the decoding altogether.
 *
 * The derived class provides: kName, create(argc, argv) (reads the arguments), signalOutletCount(),
 * attach(outlets, count, info) (after the outlets exist), dsp(sp) (the decoder's own DSP method),
 * message(selector, argc, argv), preset(selector, argc, argv), summary(char*, size_t), gate(),
 * outputs(count) (the signal vectors of the current graph) and blockSize().
 */

#pragma once

#include "gramsci.hpp"
#include "gr_gate.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace gramsci {
namespace dec {

template <class D>
class Box : public gramsci::Object<D> {
public:
    static constexpr float kHeaderH = 17.0f;
    static constexpr float kW = 190.0f;
    static constexpr float kTrackX = 22.0f;
    static constexpr float kScaleRow = 11.0f;
    static constexpr float kMeterRow = 9.0f;
    static constexpr float kAxisW = 22.0f;
    static constexpr float kStripW = 24.0f;
    static constexpr float kStripTop = 21.0f;
    static constexpr float kStripLen = 120.0f;
    static constexpr float kStripBottom = 6.0f;
    static constexpr float kMinDb = -60.0f;
    static constexpr float kMaxDb = 12.0f;
    static constexpr float kFallDbs = 30.0f;
    static constexpr int kClipTicks = 30;
    static constexpr int kMaxMeters = 64;

    // the creation arguments are kept in the box text
    static constexpr bool usesArgumentLine() { return true; }

    gramsci::Color c_bg, c_header, c_border, c_text, c_dim, c_grid, c_mute, c_vu;
    std::array<float, kMaxMeters> peak{}, level{};     // linear since the last tick; dB shown
    std::array<int, kMaxMeters> clip{};
    int shown_count = 0;
    int meter_orient = -1; // -1 = auto (> 4 outputs: vertical, <= 4: horizontal), 0 = horizontal, 1 = vertical
    std::string shown_summary;
    double meter_time = 0.0;
    t_clock* gui_clock = nullptr;

    struct Law { float db, at; };
    static const std::array<Law, 9>& law() {
        static const std::array<Law, 9> table{{{-60.0f, 0.0f}, {-48.0f, 0.08f}, {-36.0f, 0.18f}, {-24.0f, 0.32f},
                                               {-12.0f, 0.52f}, {-6.0f, 0.65f}, {0.0f, 0.78f}, {6.0f, 0.89f},
                                               {12.0f, 1.0f}}};
        return table;
    }
    static float position(float db) {
        const auto& t = law();
        if (!(db > t.front().db)) return 0.0f;
        for (size_t i = 1; i < t.size(); ++i)
            if (db <= t[i].db) return t[i - 1].at + (t[i].at - t[i - 1].at) * (db - t[i - 1].db) / (t[i].db - t[i - 1].db);
        return 1.0f;
    }
    static const std::array<float, 8>& marks() {
        static const std::array<float, 8> list{{0.0f, -12.0f, 12.0f, -24.0f, -48.0f, -6.0f, 6.0f, -36.0f}};
        return list;
    }
    static std::string markText(float db) {
        return (db > 0.0f ? "+" : "") + std::to_string(static_cast<int>(db));
    }

    template <class Rect>
    void meterBands(gramsci::Graphics& g, float db, bool dimmed, Rect&& rect) const {
        const float top = position(db);
        if (!(top > 0.0f)) return;
        if (dimmed) {
            g.setColor(c_text.withAlpha(0.45f));
            rect(0.0f, top);
            return;
        }
        struct Band { float upTo; gramsci::Color color; };
        const Band bands[] = {{-18.0f, c_vu}, {-9.0f, gramsci::Color(225, 215, 60, 255)},
                              {-0.05f, gramsci::Color(245, 145, 40, 255)}, {kMaxDb, gramsci::Color(235, 50, 55, 255)}};
        float from = 0.0f;
        for (const Band& b : bands) {
            const float to = std::min(top, position(b.upTo));
            if (to > from) {
                g.setColor(b.color);
                rect(from, to);
            }
            from = position(b.upTo);
            if (from >= top) break;
        }
    }

    bool isVertical(int count) const { return meter_orient < 0 ? count > 4 : meter_orient != 0; }

    int meterCount() {
        int count = 0;
        static_cast<D*>(this)->outputs(count);
        if (count <= 0) count = static_cast<D*>(this)->signalChannelCount();
        return std::clamp(count, 1, kMaxMeters);
    }

    float targetWidth(int count) const {
        if (!isVertical(count)) return kW;
        return std::max(kW, kAxisW + kStripW * static_cast<float>(count) + 5.0f);
    }

    float targetHeight(int count) const {
        if (isVertical(count)) return kHeaderH + kStripTop + kStripLen + kStripBottom;
        return kHeaderH + 2.0f + kScaleRow + static_cast<float>(count) * kMeterRow + 4.0f;
    }

    void updateSize(int count) {
        if (!this->hasGui()) return;
        const float w = targetWidth(count);
        const float h = targetHeight(count);
        if (std::fabs(static_cast<float>(this->width()) - w) > 0.5f ||
            std::fabs(static_cast<float>(this->height()) - h) > 0.5f)
            this->setSize(w, h);
    }

    void toggleMeterOrientation() {
        const int count = meterCount();
        meter_orient = isVertical(count) ? 0 : 1;
        updateSize(count);
        this->repaint(gramsci::LAYER_ALL);
    }

    ~Box() {
        this->stopRenderWorker();
        if (gui_clock) clock_free(gui_clock);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        c_bg = t.well;  c_header = t.surface;  c_border = t.border;  c_grid = t.grid;
        c_text = t.text;  c_dim = t.textDim;  c_mute = t.rec;  c_vu = t.vu;
    }

    void setup(const gramsci::ArgParser& p) {
        this->useTheme(p);
        D* self = static_cast<D*>(this);

        // the decoder reads its own arguments: take out those that belong to the box
        std::vector<t_atom> own;
        const auto& atoms = this->creationAtoms();
        auto isKey = [](const t_atom& a) { return a.a_type == A_SYMBOL && a.a_w.w_symbol->s_name[0] == '@'; };
        for (size_t i = 0; i < atoms.size();) {
            const std::string key = isKey(atoms[i]) ? atoms[i].a_w.w_symbol->s_name + 1 : "";
            if (key == "mute" || key == "theme" || key == "dark" || key == "light" || key == "keep") {
                size_t j = i + 1;
                while (j < atoms.size() && !isKey(atoms[j])) ++j;
                if (key == "mute")
                    self->gate().set(j == i + 1 || atom_getfloat(const_cast<t_atom*>(&atoms[i + 1])) != 0.0f, true);
                i = j;
            } else {
                own.push_back(atoms[i++]);
            }
        }
        self->create(static_cast<int>(own.size()), own.data());

        const int n = self->signalOutletCount();
        this->createDspOutlets(n, 1);
        this->hdr.inlets = 1;
        self->attach(this->hdr.out, n, this->hdr.out[n]);

        level.fill(-200.0f);
        meter_time = clock_getlogicaltime();
        if (this->hasGui()) {
            this->setResizable(false, 16, 16, false);
            updateSize(n);
            gui_clock = clock_new(this, reinterpret_cast<t_method>(&Box::onTick));
            clock_delay(gui_clock, 50.0);
        }
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(this->stateMutex());
        D* self = static_cast<D*>(this);
        self->dsp(sp);                                       // adds the decoder to the graph
        dsp_add(&Box::meterPerform, 1, this);                // and then the meters
    }

    static t_int* meterPerform(t_int* w) {
        D* self = static_cast<D*>(reinterpret_cast<Box*>(w[1]));
        if (self->gate().closed()) return w + 2;
        int count = 0;
        t_sample* const* out = self->outputs(count);
        const int n = self->blockSize();
        for (int c = 0; c < std::min(count, kMaxMeters); ++c) {
            float pk = 0.0f;
            for (int i = 0; i < n; ++i) pk = std::max(pk, static_cast<float>(std::fabs(out[c][i])));
            self->peak[static_cast<size_t>(c)] = std::max(self->peak[static_cast<size_t>(c)], pk);
        }
        return w + 2;
    }

    static void onTick(Box* b) {
        gramsci::StateLock lk(b->stateMutex());
        D* self = static_cast<D*>(b);
        const float fall = kFallDbs * static_cast<float>(std::max(0.0, clock_gettimesince(b->meter_time))) / 1000.0f;
        b->meter_time = clock_getlogicaltime();
        int count = 0;
        self->outputs(count);
        bool changed = count != b->shown_count;
        b->shown_count = count;
        if (changed) b->updateSize(b->meterCount());
        for (size_t i = 0; i < b->level.size(); ++i) {
            float db = std::max(b->peak[i] > 1e-9f ? 20.0f * std::log10(b->peak[i]) : -200.0f, b->level[i] - fall);
            if (db < kMinDb) db = -200.0f;
            changed = changed || std::fabs(db - b->level[i]) > 0.2f;
            b->level[i] = db;
            if (b->peak[i] >= 0.999f) {
                changed = changed || b->clip[i] == 0;
                b->clip[i] = kClipTicks;
            } else if (b->clip[i] > 0) {
                changed = changed || --b->clip[i] == 0;
            }
            b->peak[i] = 0.0f;
        }
        char text[64] = "";
        self->summary(text, sizeof text);
        if (b->shown_summary != text) {
            b->shown_summary = text;
            changed = true;
        }
        if (changed) b->repaint(gramsci::LAYER_MAIN);
        clock_delay(b->gui_clock, 50.0);
    }

    void setMute(bool on) {
        static_cast<D*>(this)->gate().set(on, pd_getdspstate() == 0);
        this->repaint(gramsci::LAYER_MAIN);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        D* self = static_cast<D*>(this);
        if (s && std::strcmp(s->s_name, "mute") == 0) {
            setMute(argc == 0 ? !self->gate().mute : atom_getfloat(argv) != 0.0f);
            return;
        }
        self->message(s, argc, argv);
        this->repaint(gramsci::LAYER_MAIN);
    }

    static void presetMethod(Box* b, t_symbol* s, int argc, t_atom* argv) {
        gramsci::StateLock lk(b->stateMutex());
        static_cast<D*>(b)->preset(s, argc, argv);
    }

    static void registerDecoder() {
        D::registerClass(D::kName, true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
        class_addmethod(D::pdClass(), reinterpret_cast<t_method>(&Box::presetMethod), gensym("gr-preset"),
                        A_GIMME, 0);
    }

    void declareProperties(typename gramsci::Object<D>::PropertyBuilder& b) {
        b.addInfo("Instantiation", this->creationLine());
        b.section("General");
        b.addBool("Mute", "mute", static_cast<D*>(this)->gate().mute);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || std::strcmp(method, "mute") != 0 || argc < 1) return;
        gramsci::StateLock lk(this->stateMutex());
        setMute(atom_getfloat(argv) != 0.0f);
    }

    void mousePressed(float x, float y, int, int) {
        if (y <= kHeaderH && x >= static_cast<float>(this->width()) - 22.0f)
            setMute(!static_cast<D*>(this)->gate().mute);
        else if (y > kHeaderH)
            toggleMeterOrientation();
    }

    void draw(gramsci::Graphics& g) {
        D* self = static_cast<D*>(this);
        const bool muted = self->gate().mute;
        const float W = static_cast<float>(this->width()), H = static_cast<float>(this->height());
        const float cy = kHeaderH * 0.5f;
        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 5.0f);
        g.setColor(c_header);
        g.fillRoundedRect(0.0f, 0.0f, W, kHeaderH, 5.0f);
        g.fillRect(0.0f, kHeaderH - 5.0f, W, 5.0f);

        const float nameW = this->drawObjectName(g, D::kName, 6.0f, cy, 8.5f, c_text, c_header);
        char text[64] = "";
        self->summary(text, sizeof text);
        const float tw = this->textWidth(text, 7.5f);
        if (6.0f + nameW + 6.0f + tw < W - 24.0f) {
            g.setColor(c_dim);
            this->drawTextCY(g, text, W - 25.0f - tw, cy, tw + 4.0f, 7.5f);
        }

        const float mx = W - 19.0f, my = cy - 6.5f;
        if (muted) {
            g.setColor(c_mute.withAlpha(0.2f));
            g.fillRoundedRect(mx, my, 13.0f, 13.0f, 3.0f);
        }
        g.setColor(muted ? c_mute : c_grid);
        g.strokeRoundedRect(mx + 0.5f, my + 0.5f, 12.0f, 12.0f, 3.0f, 1.0f);
        g.setColor(muted ? c_mute : c_text.withAlpha(0.6f));
        this->drawTextCY(g, "M", mx + (13.0f - this->textWidth("M", 8.0f)) * 0.5f, cy, 12.0f, 8.0f);

        const int count = meterCount();
        const bool vert = isVertical(count);
        if (vert) {
            const float top = kHeaderH + kStripTop, len = kStripLen, x0 = kAxisW;
            const float right = x0 + kStripW * static_cast<float>(count);
            std::vector<float> taken;
            for (const float db : marks()) {
                const float y = top + len * (1.0f - position(db));
                bool fits = true;
                for (const float other : taken) fits = fits && std::fabs(other - y) >= 8.0f;
                if (!fits) continue;
                taken.push_back(y);
                const std::string t = markText(db);
                const float tw = this->textWidth(t, 6.5f);
                g.setColor(c_text.withAlpha(db == 0.0f ? 1.0f : 0.7f));
                this->drawTextCY(g, t, x0 - 2.0f - tw, y, tw + 4.0f, 6.5f);
                g.setColor(c_text.withAlpha(db == 0.0f ? 0.35f : 0.14f));
                g.fillRect(x0, y, right - x0, 1.0f);
            }
            for (int c = 0; c < count; ++c) {
                const float left = x0 + kStripW * static_cast<float>(c), cx = left + kStripW * 0.5f;
                const std::string label = std::to_string(c);
                const float tw = this->textWidth(label, 8.0f);
                g.setColor(c_text.withAlpha(0.9f));
                this->drawTextCY(g, label, cx - tw * 0.5f, kHeaderH + 9.0f, tw + 4.0f, 8.0f);
                g.setColor(c_grid);
                g.fillRect(cx - 2.0f, top, 4.0f, len);
                meterBands(g, level[static_cast<size_t>(c)], muted,
                           [&](float a, float b) { g.fillRect(cx - 2.0f, top + len * (1.0f - b), 4.0f, len * (b - a)); });
                if (clip[static_cast<size_t>(c)] > 0) {
                    g.setColor(gramsci::Color(235, 50, 55, 255));
                    g.fillRect(cx - 3.0f, top - 4.0f, 6.0f, 4.0f);
                }
            }
        } else {
            const float rh = kMeterRow, x0 = kTrackX, w = std::max(4.0f, W - 7.0f - x0);
            const float top = kHeaderH + 2.0f + kScaleRow;
            std::vector<std::pair<float, float>> taken;
            for (const float db : marks()) {
                const std::string t = markText(db);
                const float x = x0 + w * position(db), tw = this->textWidth(t, 6.5f);
                const float left = std::clamp(x - tw * 0.5f, x0 - 4.0f, x0 + w + 6.0f - tw), right = left + tw;
                bool fits = true;
                for (const auto& [a, b] : taken) fits = fits && (right + 3.0f <= a || left >= b + 3.0f);
                if (!fits) continue;
                taken.push_back({left, right});
                g.setColor(c_text.withAlpha(db == 0.0f ? 1.0f : 0.7f));
                this->drawTextCY(g, t, left, kHeaderH + 7.0f, tw + 4.0f, 6.5f);
                g.setColor(c_text.withAlpha(db == 0.0f ? 0.35f : 0.14f));
                g.fillRect(x, top, 1.0f, static_cast<float>(count) * rh);
            }
            for (int c = 0; c < count; ++c) {
                const float cy = top + (static_cast<float>(c) + 0.5f) * rh;
                const std::string label = std::to_string(c);
                const float tw = this->textWidth(label, 7.0f);
                g.setColor(c_text.withAlpha(0.9f));
                this->drawTextCY(g, label, x0 - 5.0f - tw, cy, tw + 4.0f, 7.0f);
                const float t = std::max(3.0f, rh * 0.4f);
                g.setColor(c_grid);
                g.fillRect(x0, cy - t * 0.5f, w, t);
                meterBands(g, level[static_cast<size_t>(c)], muted,
                           [&](float a, float b) { g.fillRect(x0 + w * a, cy - t * 0.5f, w * (b - a), t); });
                if (clip[static_cast<size_t>(c)] > 0) {
                    g.setColor(gramsci::Color(235, 50, 55, 255));
                    g.fillRect(x0 + w - 4.0f, cy - t * 0.5f - 1.0f, 4.0f, t + 2.0f);
                }
            }
        }
        if (muted) {
            const char* word = "muted";
            const float ww = this->textWidth(word, 9.0f);
            const float mtop = vert ? kHeaderH + kStripTop : kHeaderH + 2.0f + kScaleRow;
            const float mbot = vert ? kHeaderH + kStripTop + kStripLen : H - 4.0f;
            g.setColor(c_mute);
            this->drawTextCY(g, word, (W - ww) * 0.5f, (mtop + mbot) * 0.5f, ww + 4.0f, 9.0f);
        }
        if (!this->isPlugDataBackend()) {
            g.setColor(c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 5.0f, 1.0f);
        }
    }
};

}  // namespace dec
}  // namespace gramsci
