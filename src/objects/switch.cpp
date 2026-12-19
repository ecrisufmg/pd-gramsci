/**
 * @file switch.cpp
 * @brief Modern toggle switch and multi-state slide switch for Pure Data and PlugData
 *
 * Supports:
 *  - 2-state boolean toggle (modern capsule / pill switch)
 *  - Multi-state sliding selector (@states N)
 *  - Smooth visual transition animation (@animate 1, default ~100ms)
 *  - Horizontal and vertical orientations
 *  - Integrated optional text label (@label "Power", @labelpos left|right|top|bottom)
 *  - Color themes (@theme, [theme name(, [; gramsci-theme name() or own light/dark colors,
 *    each of which can be replaced
 *  - Resizable with responsive geometry
 */

#include "gramsci.hpp"
#include "gr_controls.h"
#include <cmath>
#include <algorithm>
#include <string>

class PxSwitch : public gramsci::Object<PxSwitch> {
public:
    static constexpr bool hasLoadbang() { return true; }
    static constexpr int kMaxStates = 32;
    static constexpr float kLabelSize = 8.5f;

    int num_states = 2;
    int state = 0;
    float visual_pos = 0.0f; // 0.0 to 1.0
    float target_pos = 0.0f;

    bool vertical = false;
    bool animate = true;
    float anim_speed = 0.32f; // Easing step per tick

    t_clock* anim_clock = nullptr;
    bool anim_running = false;

    std::string label;
    std::string label_pos = "right"; // right, left, top, bottom
    bool dark = false;
    // @style: the look of a two-state switch (rotary also supports multi-state)
    static constexpr const char* kStyles[] = {"slide", "check", "led", "icon", "rocker", "pair", "rotary"};
    enum Style { Slide, Check, Led, Icon, Rocker, Pair, Rotary };
    int style = Slide;
    std::string on_icon, off_icon, on_text = "on", off_text = "off";
    float press_x = 0.0f, press_y = 0.0f;
    int press_state = 0;
    bool dragging = false;

    gramsci::Color c_bg;
    gramsci::Color c_track_border;
    gramsci::Color c_accent;
    gramsci::Color c_thumb;
    gramsci::Color c_thumb_border;
    gramsci::Color c_label;
    gramsci::Color c_thumb_on;           // themes: second thumb color, for tracks where c_thumb has little contrast
    gramsci::Color c_tick, c_tick_on;    // position dots, from the first to the last state
    gramsci::Color c_surface;            // box behind switch and label, painted only if a theme asks for it
    bool show_bg = false;

    ~PxSwitch() {
        if (anim_clock) clock_free(anim_clock);
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_bg           = Color::fromHSB(0.0f, 0.0f, dark ? 0.22f : 0.80f);
        c_track_border = Color::fromHSB(0.0f, 0.0f, dark ? 0.30f : 0.65f);
        c_accent       = Color::fromHSB(0.58f, 0.70f, 0.88f);
        c_thumb        = Color::fromHSB(0.0f, 0.0f, 0.98f);
        c_thumb_border = Color::fromHSB(0.0f, 0.0f, dark ? 0.40f : 0.75f);
        c_label        = dark ? Color(0xEE, 0xEE, 0xEE) : Color(0x22, 0x22, 0x22);
        c_thumb_on     = c_thumb;
        c_tick         = c_tick_on = Color(255, 255, 255, 60);
        show_bg        = false;
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark           = t.dark();
        show_bg        = t.background;
        c_surface      = t.surface;
        c_bg           = t.well;
        c_track_border = t.border;
        c_accent       = t.button;
        c_thumb        = t.textDim;
        const gramsci::Color onBtn = gramsci::theme::contrastInk(t.button);
        c_thumb_on     = onBtn;
        c_thumb_border = t.border;
        c_label        = t.text;
        c_tick         = t.textDim.withAlpha(0.55f);
        c_tick_on      = onBtn.withAlpha(0.55f);
    }

    void setup(const gramsci::ArgParser& parser) {
        if (parser.hasFlag("vert vertical")) vertical = parser.getBool("vert vertical", true);
        else if (parser.hasFlag("horiz horizontal")) vertical = false;

        num_states = std::clamp(static_cast<int>(parser.getFloat("states n", 2.0f)), 2, kMaxStates);
        animate = parser.getBool("animate anim", true);

        setTheme(parser.getBool("dark", false));
        useTheme(parser);
        // explicit colors win over the theme
        c_bg           = colorArg(parser, "bg bgcolor", c_bg);
        c_track_border = colorArg(parser, "border bordercolor", c_track_border);
        c_accent       = colorArg(parser, "accent color", c_accent);
        if (parser.has("thumb thumbcolor")) c_thumb = c_thumb_on = colorArg(parser, "thumb thumbcolor", c_thumb);
        c_thumb_border = colorArg(parser, "thumbborder", c_thumb_border);
        c_label        = colorArg(parser, "labelcolor textcolor fg", c_label);

        label = parser.getText("label text", "");
        label_pos = parser.getString("labelpos pos", "right");

        // Initial state from the flag or positionals: a number is the state, words are the label
        std::vector<std::string> words;
        for (const auto& v : parser.positional()) {
            if (v.is_symbol) words.push_back(v.raw);
            else state = std::clamp(static_cast<int>(v.f), 0, num_states - 1);
        }
        if (label.empty()) label = gramsci::joinWords(words);
        if (parser.hasFlag("state"))
            state = std::clamp(static_cast<int>(parser.getFloat("state", 0.0f)), 0, num_states - 1);

        style = styleIndex(parser.getString("style", "slide"));
        on_icon = parser.getString("onicon", "");
        off_icon = parser.getString("officon", "");
        on_text = parser.getText("ontext", "on");
        off_text = parser.getText("offtext", "off");

        // Default size: the track plus the room the label needs
        float defW = vertical ? 22.0f : 40.0f;
        float defH = vertical ? 40.0f : 22.0f;
        if (style == Check || style == Led || style == Icon) defW = defH = 22.0f;
        else if (style == Rotary) { defW = defH = 36.0f; }
        else if (style == Rocker) { defW = 24.0f; defH = 36.0f; }
        else if (style == Pair) {
            defW = 2.0f * std::max(textWidth(on_text, kLabelSize), textWidth(off_text, kLabelSize)) + 24.0f;
            defH = 22.0f;
        }
        if (!label.empty()) {
            if (label_pos == "left" || label_pos == "right") defW += textWidth(label, kLabelSize) + 10.0f;
            else {
                defW = std::max(defW, textWidth(label, kLabelSize) + 6.0f);
                defH += 16.0f;
            }
        }
        setResizable(true, 18, 18, false);
        setSize(parser.getFloat("width w", defW), parser.getFloat("height h", defH));

        visual_pos = static_cast<float>(state) / static_cast<float>(num_states - 1);
        target_pos = visual_pos;

        anim_clock = clock_new(this, reinterpret_cast<t_method>(&PxSwitch::onAnimTick));

        createInlets(1);
        createOutlets(1);
    }

    static int styleIndex(const std::string& name) {
        if (name == "knob" || name == "dial") return Rotary;
        for (int i = 0; i < 7; ++i)
            if (name == kStyles[i]) return i;
        return Slide;
    }

    gramsci::controls::Ink ink() const {
        return {c_bg, c_track_border, c_accent, gramsci::theme::contrastInk(c_accent), c_thumb, c_label};
    }

    void drawRotary(gramsci::Graphics& g, float x, float y, float w, float h) {
        constexpr float kPi = 3.14159265358979323846f;
        constexpr float kStart = 0.75f * kPi;
        constexpr float kSweep = 1.50f * kPi;
        const float side = std::min(w, h);
        const float cx = x + w * 0.5f;
        const float cy = y + h * 0.5f;
        const float r_knob = std::max(5.0f, side * 0.33f);
        const float r_tick = std::max(r_knob + 2.5f, side * 0.45f);

        // State detent marks around the rotary dial
        for (int i = 0; i < num_states; ++i) {
            const float f = (num_states > 1) ? static_cast<float>(i) / static_cast<float>(num_states - 1) : 0.0f;
            const float ang = kStart + f * kSweep;
            const float dx = std::cos(ang);
            const float dy = std::sin(ang);
            const bool active = (i == state);
            g.setColor(active ? c_accent : c_track_border);
            if (num_states <= 12) {
                const float dot_r = active ? 2.1f : 1.4f;
                g.fillEllipse(cx + dx * r_tick - dot_r, cy + dy * r_tick - dot_r, dot_r * 2.0f, dot_r * 2.0f);
            } else {
                const float r0 = r_knob + 1.5f;
                const float r1 = r_tick + 1.0f;
                g.drawLine(cx + dx * r0, cy + dy * r0, cx + dx * r1, cy + dy * r1, active ? 1.8f : 1.0f);
            }
        }

        // Subtle shadow
        g.setColor(gramsci::Color(0, 0, 0, 45));
        g.fillEllipse(cx - r_knob, cy - r_knob + 1.0f, r_knob * 2.0f, r_knob * 2.0f);

        // Knob body
        g.setColor(c_bg);
        g.fillEllipse(cx - r_knob, cy - r_knob, r_knob * 2.0f, r_knob * 2.0f);
        g.setColor(state > 0 ? c_accent : c_track_border);
        g.strokeEllipse(cx - r_knob, cy - r_knob, r_knob * 2.0f, r_knob * 2.0f, 1.3f);

        // Pointer line animated by visual_pos
        const float ang = kStart + visual_pos * kSweep;
        const float px = std::cos(ang);
        const float py = std::sin(ang);
        g.setColor(state > 0 ? c_accent : c_thumb);
        g.drawLine(cx + px * (r_knob * 0.22f), cy + py * (r_knob * 0.22f),
                   cx + px * (r_knob * 0.80f), cy + py * (r_knob * 0.80f),
                   std::max(1.8f, r_knob * 0.18f));
    }

    // every look but the slide, inside the track rectangle
    void drawStyle(gramsci::Graphics& g, float x, float y, float w, float h) {
        namespace ctl = gramsci::controls;
        if (style == Rotary) {
            drawRotary(g, x, y, w, h);
            return;
        }
        const bool on = state > 0;
        const float side = std::min(w, h), cx = x + w * 0.5f, cy = y + h * 0.5f;
        const float sx = cx - side * 0.5f, sy = cy - side * 0.5f;
        if (style == Check) ctl::check(g, sx, sy, side, on, ink());
        else if (style == Led) ctl::led(g, sx, sy, side, on, ink(), on ? on_icon : (off_icon.empty() ? on_icon : off_icon));
        else if (style == Icon) {
            const std::string name = on ? (on_icon.empty() ? "power" : on_icon)
                                        : (off_icon.empty() ? (on_icon.empty() ? "power" : on_icon) : off_icon);
            g.setColor(on ? c_accent : c_thumb);
            g.drawLucideIcon(name, sx + 2.0f, sy + 2.0f, side - 4.0f, std::max(1.4f, side / 14.0f));
        } else if (style == Rocker) ctl::rocker(g, x, y, w, h, on, ink());
        else {
            ctl::pair(g, x, y, w, h, on, ink());
            for (int i = 0; i < 2; ++i) {
                const std::string& t = i ? on_text : off_text;
                const float tx = x + w * 0.5f * static_cast<float>(i) + (w * 0.5f - textWidth(t, kLabelSize)) * 0.5f;
                g.setColor((i == 1) == on ? ink().accentInk : c_label);
                drawTextCY(g, t, tx, cy, w * 0.5f, kLabelSize);
            }
        }
    }

    void onResized(int, int) {
        repaint(gramsci::LAYER_MAIN);
    }

    void setTargetState(int s, bool emitOutput) {
        state = std::clamp(s, 0, num_states - 1);
        target_pos = (num_states > 1) ? static_cast<float>(state) / static_cast<float>(num_states - 1) : 0.0f;

        if (!animate) {
            visual_pos = target_pos;
            anim_running = false;
            repaint(gramsci::LAYER_MAIN);
        } else {
            if (!anim_running) {
                anim_running = true;
                clock_delay(anim_clock, 15);
            }
        }

        if (emitOutput) {
            outletFloat(0, static_cast<float>(state));
        }
    }

    static void onAnimTick(PxSwitch* self) {
        gramsci::StateLock lk(self->stateMutex());
        float diff = self->target_pos - self->visual_pos;
        if (std::abs(diff) < 0.015f) {
            self->visual_pos = self->target_pos;
            self->anim_running = false;
        } else {
            self->visual_pos += diff * self->anim_speed;
            clock_delay(self->anim_clock, 16);
        }
        self->repaint(gramsci::LAYER_MAIN);
    }

    void getTrackRect(float& tx, float& ty, float& tw, float& th) const {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        if (label.empty()) {
            tx = 1.0f;
            ty = 1.0f;
            tw = std::max(10.0f, w - 2.0f);
            th = std::max(10.0f, h - 2.0f);
            return;
        }

        const float lbl_space = textWidth(label, kLabelSize) + 8.0f;
        if (label_pos == "right") {
            tw = std::max(16.0f, w - lbl_space - 2.0f);
            th = std::max(10.0f, h - 2.0f);
            tx = 1.0f;
            ty = (h - th) * 0.5f;
        } else if (label_pos == "left") {
            tw = std::max(16.0f, w - lbl_space - 2.0f);
            th = std::max(10.0f, h - 2.0f);
            tx = w - tw - 1.0f;
            ty = (h - th) * 0.5f;
        } else if (label_pos == "bottom") {
            tw = std::max(10.0f, w - 2.0f);
            th = std::max(14.0f, h - 16.0f);
            tx = (w - tw) * 0.5f;
            ty = 1.0f;
        } else { // top
            tw = std::max(10.0f, w - 2.0f);
            th = std::max(14.0f, h - 16.0f);
            tx = (w - tw) * 0.5f;
            ty = h - th - 1.0f;
        }
    }

    void mousePressed(float x, float y, int /*btn*/, int /*mods*/) {
        float tx, ty, tw, th;
        getTrackRect(tx, ty, tw, th);
        press_x = x;
        press_y = y;
        press_state = state;
        dragging = false;

        if (num_states == 2) {
            setTargetState(1 - state, true);
        } else if (style == Rotary) {
            setTargetState((state + 1) % num_states, true);
        } else {
            float frac = vertical ? (1.0f - (y - ty) / std::max(1.0f, th))
                                  : ((x - tx) / std::max(1.0f, tw));
            frac = std::clamp(frac, 0.0f, 1.0f);
            int s = static_cast<int>(std::round(frac * (num_states - 1)));
            if (s == state) {
                s = (state + 1) % num_states;
            }
            setTargetState(s, true);
        }
    }

    void mouseDragged(float x, float y, float /*dx*/, float /*dy*/, int /*mods*/) {
        // a click that trembles must not undo itself
        if (!dragging && std::hypot(x - press_x, y - press_y) < 4.0f) return;
        dragging = true;
        if (style == Rotary) {
            const float span = std::max(64.0f, static_cast<float>(num_states) * 10.0f);
            const float delta = ((x - press_x) - (y - press_y)) / span;
            const float base = (num_states > 1) ? static_cast<float>(press_state) / static_cast<float>(num_states - 1) : 0.0f;
            const float frac = std::clamp(base + delta, 0.0f, 1.0f);
            const int s = std::clamp(static_cast<int>(std::round(frac * (num_states - 1))), 0, num_states - 1);
            if (s != state) {
                setTargetState(s, true);
            }
            return;
        }
        float tx, ty, tw, th;
        getTrackRect(tx, ty, tw, th);

        float frac = vertical ? (1.0f - (y - ty) / std::max(1.0f, th))
                              : ((x - tx) / std::max(1.0f, tw));
        frac = std::clamp(frac, 0.0f, 1.0f);
        int s = std::clamp(static_cast<int>(std::round(frac * (num_states - 1))), 0, num_states - 1);
        if (s != state) {
            setTargetState(s, true);
        }
    }

    void draw(gramsci::Graphics& g) {
        float tx, ty, tw, th;
        getTrackRect(tx, ty, tw, th);

        float r = std::min(tw, th) * 0.5f;

        if (show_bg) {
            g.setColor(c_surface);
            g.fillRoundedRect(0.0f, 0.0f, static_cast<float>(width()), static_cast<float>(height()), 4.0f);
        }

        if (style == Rotary || (style != Slide && num_states == 2)) {
            drawStyle(g, tx, ty, tw, th);
            drawLabel(g, tx, tw);
            return;
        }

        // Interpolated track color
        gramsci::Color track_col = gramsci::Color::lerp(c_bg, c_accent, visual_pos);
        g.setColor(track_col);
        g.fillRoundedRect(tx, ty, tw, th, r);

        // Track border
        g.setColor(c_track_border);
        g.strokeRoundedRect(tx, ty, tw, th, r, 1.0f);

        // Multi-state tick dots along track
        if (num_states > 2) {
            g.setColor(gramsci::Color::lerp(c_tick, c_tick_on, visual_pos));
            for (int i = 0; i < num_states; ++i) {
                float f = static_cast<float>(i) / static_cast<float>(num_states - 1);
                float dot_x, dot_y;
                if (!vertical) {
                    dot_x = tx + r + (tw - 2.0f * r) * f;
                    dot_y = ty + r;
                } else {
                    dot_x = tx + r;
                    dot_y = ty + th - r - (th - 2.0f * r) * f;
                }
                g.fillEllipse(dot_x - 1.5f, dot_y - 1.5f, 3.0f, 3.0f);
            }
        }

        // Thumb geometry
        float thumb_pad = std::max(1.5f, r * 0.12f);
        float thumb_r = r - thumb_pad;

        float cx, cy;
        if (!vertical) {
            float start_x = tx + r;
            float end_x = tx + tw - r;
            cx = start_x + (end_x - start_x) * visual_pos;
            cy = ty + r;
        } else {
            float start_y = ty + th - r;
            float end_y = ty + r;
            cx = tx + r;
            cy = start_y + (end_y - start_y) * visual_pos;
        }

        // Thumb subtle shadow
        g.setColor(gramsci::Color(0, 0, 0, 45));
        g.fillEllipse(cx - thumb_r, cy - thumb_r + 1.0f, thumb_r * 2.0f, thumb_r * 2.0f);

        // Thumb fill: of the two thumb colors, the one that stands out from the track
        auto luma = [](const gramsci::Color& c) { return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b; };
        const bool first = std::abs(luma(c_thumb) - luma(track_col)) >= std::abs(luma(c_thumb_on) - luma(track_col));
        g.setColor(first ? c_thumb : c_thumb_on);
        g.fillEllipse(cx - thumb_r, cy - thumb_r, thumb_r * 2.0f, thumb_r * 2.0f);

        // Thumb border
        g.setColor(c_thumb_border);
        g.strokeEllipse(cx - thumb_r, cy - thumb_r, thumb_r * 2.0f, thumb_r * 2.0f, 1.0f);

        drawLabel(g, tx, tw);
    }

    void drawLabel(gramsci::Graphics& g, float tx, float tw) {
        // Draw label if configured
        if (!label.empty()) {
            g.setColor(c_label);
            float w = static_cast<float>(width());
            float h = static_cast<float>(height());
            float fs = kLabelSize;
            float tw_txt = textWidth(label, fs);
            if (label_pos == "right") {
                drawTextCY(g, label, tx + tw + 6.0f, h * 0.5f, w - tx - tw - 8.0f, fs);
            } else if (label_pos == "left") {
                drawTextCY(g, label, std::max(2.0f, tx - tw_txt - 6.0f), h * 0.5f, tx - 4.0f, fs);
            } else if (label_pos == "bottom") {
                drawTextCY(g, label, 2.0f, h - 8.0f, w - 4.0f, fs);
            } else { // top
                drawTextCY(g, label, 2.0f, 8.0f, w - 4.0f, fs);
            }
        }
    }

    void onFloat(int, float f) {
        setTargetState(static_cast<int>(f), true);
    }

    void onBang(int) {
        setTargetState((state + 1) % num_states, true);
    }

    // the loadbang of the patch: the current state, without advancing it
    void onLoadbang() { outletFloat(0, static_cast<float>(state)); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;

        if (sel == "set" && argc > 0) {
            setTargetState(static_cast<int>(atom_getfloat(&argv[0])), false);
        } else if (sel == "get") {
            outletFloat(0, static_cast<float>(state));
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "label") { label = gramsci::atomsToText(argc, argv); return true; }
        if (sel == "onicon") { on_icon = gramsci::atomsToText(argc, argv); return true; }
        if (sel == "officon") { off_icon = gramsci::atomsToText(argc, argv); return true; }
        if (sel == "ontext") { on_text = gramsci::atomsToText(argc, argv); return true; }
        if (sel == "offtext") { off_text = gramsci::atomsToText(argc, argv); return true; }
        if (sel == "style" && argc > 0) {
            style = argv[0].a_type == A_SYMBOL ? styleIndex(argv[0].a_w.w_symbol->s_name)
                                               : std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, 6);
            return true;
        }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "states") {
            num_states = std::clamp(static_cast<int>(v), 2, kMaxStates);
            setTargetState(state, false);
        } else if (sel == "animate") animate = (v != 0.0f);
        else if (sel == "vert") {
            const bool on = (v != 0.0f);
            // turn the box too, unless it was already drawn for that orientation
            const int w = width(), h = height();
            if (on != vertical && label.empty() && (on ? w > h : h > w)) setSize(static_cast<float>(h), static_cast<float>(w));
            vertical = on;
        } else if (sel == "labelpos") {
            static const char* const kPos[] = {"right", "left", "top", "bottom"};
            label_pos = kPos[gramsci::choiceIndex(argc, argv, {"right", "left", "top", "bottom"}, 0)];
        } else if (sel == "dark") {
            clearThemeName();
            setTheme(v != 0.0f);
        }
        else if (sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "border") c_track_border = Color::fromParam(argc, argv, c_track_border);
        else if (sel == "accent") c_accent = Color::fromParam(argc, argv, c_accent);
        else if (sel == "thumb") {
            // an unchanged field of the properties panel keeps the two thumb colors of a theme
            const Color c = Color::fromParam(argc, argv, c_thumb);
            if (c.toHex() != c_thumb.toHex()) c_thumb = c_thumb_on = c;
        }
        else if (sel == "thumbborder") c_thumb_border = Color::fromParam(argc, argv, c_thumb_border);
        else if (sel == "labelcolor") c_label = Color::fromParam(argc, argv, c_label);
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) { w.msg("set", {static_cast<float>(state)}); }
    void presetOutput() { outletFloat(0, static_cast<float>(state)); }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addInt("States", "states", num_states, 2, kMaxStates);
        b.addBool("Vertical", "vert", vertical);
        b.addBool("Animate", "animate", animate);
        b.addCombo("Style", "style", style, {"slide", "check", "led", "icon", "rocker", "pair", "rotary"});
        b.addText("Icon when on", "onicon", on_icon.c_str());
        b.addText("Icon when off", "officon", off_icon.c_str());
        b.addText("Text on (pair)", "ontext", on_text.c_str());
        b.addText("Text off (pair)", "offtext", off_text.c_str());

        b.section("Label");
        b.addText("Text", "label", label.c_str());
        const int pos = label_pos == "left" ? 1 : label_pos == "top" ? 2 : label_pos == "bottom" ? 3 : 0;
        b.addCombo("Position", "labelpos", pos, {"right", "left", "top", "bottom"});
        b.addColor("Color", "labelcolor", c_label.toHex().c_str());

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Track off", "bg", c_bg.toHex().c_str());
        b.addColor("Track on", "accent", c_accent.toHex().c_str());
        b.addColor("Track border", "border", c_track_border.toHex().c_str());
        b.addColor("Thumb", "thumb", c_thumb.toHex().c_str());
        b.addColor("Thumb border", "thumbborder", c_thumb_border.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }
};

namespace {
void registerToggle() {
    static bool done = false;
    if (done) return;
    done = true;
    PxSwitch::registerClass("gr.toggle");
    PxSwitch::registerAlias("gr.tgl");
}
}  // namespace

extern "C" void setup_gr0x2etoggle(void) { registerToggle(); }
extern "C" void setup_gr0x2etgl(void) { registerToggle(); }
