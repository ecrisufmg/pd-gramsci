/**
 * @file clock.cpp
 * @brief gr.clock - transport clock: play/pause and stop buttons, editable time fields (C++17, gramsci.hpp)
 *
 * Buttons show what can be done now (same look as the other transports, gr_transport.h):
 *   stopped: play.   running: pause, stop.   paused: play (resume), stop.
 *   The stop slot stays reserved while stopped, so nothing moves when the state changes.
 *
 * Time fields (hours, minutes, seconds, fraction or frames) are edited one at a time, like gr.numbox:
 *   - drag up/down (after 4 px): 1 pixel = 1 unit of the field, carrying into the other fields;
 *     with Shift the step is the power of ten of the digit under the pointer;
 *   - click without dragging (or double click): typing mode (digits, Enter confirms, Esc cancels,
 *     Backspace deletes). Clicking the object again also confirms.
 *   - Keys come from Pd's #key/#keyname (and "luakeys" in PlugData). A [key] object (or [keyname] +
 *     [pack f s]) connected to the third inlet works too. PlugData on macOS: while typing the object
 *     captures the keyboard itself (gr_keymon.h).
 * Shift+click (without dragging) stops. With the buttons hidden, a click outside the digits
 * toggles play/pause.
 *
 * Messages: play, pause, stop | reset, <float> / state N (0 stop, 1 play, 2 pause), bang,
 *   time <sec> (set and output), set <sec> (set, silent), speed <x>, edit [h|min|sec|frac],
 *   format minsec|hms|sec|smpte, tcfps, datafps, guifps, buttons|editable|click|labels|icon 0|1,
 *   fontsize, width, height, size <w> <h>, theme <name>, dark 0|1, bgcolor, color, iconcolor, playcolor,
 *   pausecolor, editcolor, properties.
 * Themes (gr_theme.h): @theme, [theme name(, and [; gramsci-theme name( for every object at once.
 * Inlets: 0 = control, 1 = set the time silently, 2 = keys.
 * Outlets: 0 = list (minutes seconds), 1 = total seconds (float).
 * Time comes from Pd's logical clock.
 */

#include "gramsci.hpp"
#include "gr_transport.h"
#include "gr_keymon.h"
#include <array>
#include <cmath>
#include <optional>

class GrClock : public gramsci::Object<GrClock> {
public:
    enum State { STOP = 0, PLAY = 1, PAUSE = 2 };
    enum Format { MINSEC = 0, HMS = 1, SEC = 2, SMPTE = 3 };
    enum FieldId { F_HOUR = 0, F_MIN, F_SEC, F_FRAC };
    enum KeySource { SRC_KEY = 0, SRC_KEYNAME, SRC_LUA, SRC_PIN_CODE, SRC_PIN_NAME, SRC_NATIVE, SRC_COUNT };
    enum { KEY = 100, KEYNAME = 101, LUAKEYS = 102 };   // ids of the bound symbols

    static constexpr double kMaxTime = 9999999.0;       // seconds
    static constexpr float kDragThreshold = 4.0f;

    struct Field {
        FieldId id = F_SEC;
        int pad = 2;               // digits always written (zero padded)
        int cells = 2;             // digit cells reserved, so the layout does not move
        int max_digits = 2;        // typing limit (older digits drop out)
        char sep = 0;              // separator before the field
        const char* label = "";
    };

    struct Box {                   // a field placed on screen
        Field f;
        int ndig = 2;              // digit cells in use
        float x0 = 0, x1 = 0;      // digits
        float hit0 = 0, hit1 = 0;  // mouse area
    };

    struct Layout {
        bool buttons = false, labels = false, dot = false;
        gramsci::transport::ButtonRect play{gramsci::transport::Button::Play, 0, 0, 16};
        gramsci::transport::ButtonRect stop{gramsci::transport::Button::Stop, 0, 0, 16};
        float button_gap = 6.0f;
        float dot_x = 0, dot_d = 6;
        float fs = 12, label_fs = 8, cw = 8, sw = 4, cy = 10, label_y = 0;
        std::vector<Box> boxes;
    };

    State state = STOP;
    double base_s = 0.0;           // seconds accumulated up to t_start
    double t_start = 0.0;          // logical time when play started
    double shown_s = 0.0;          // value drawn
    float speed = 1.0f;

    Format format = MINSEC;
    float tc_fps = 25.0f;
    float font_override = 0.0f;
    bool show_icon = false;        // state lamp (dot)
    bool show_buttons = true;
    bool show_labels = true;
    bool editable = true;
    bool click_enabled = true;
    bool dark = true;
    float data_fps = 10.0f;
    double last_out_t = -1e12;     // logical time of the last output

    gramsci::Color c_bg, c_text, c_icon, c_play, c_pause, c_edit;
    // set by a theme: outline of the bar, and the second ink for digits over a strong edit highlight
    std::optional<gramsci::Color> c_border, c_on_edit;

    // interaction
    bool potential_drag = false, dragging = false, press_shift = false, drag_shift = false, shift_key = false;
    int press_field = -1, last_press_field = -1, press_digits = 2;
    float press_y = 0.0f, last_drag_y = 0.0f, last_drag_x = 0.0f, drag_acc = 0.0f;
    double last_press_t = -1e12;
    bool typing = false, replace_on_type = false;
    int edit_field = -1;
    std::string buffer;

    // the same key press may arrive through more than one route (#key, #keyname, [key] in the third inlet)
    double key_time = -1.0;
    std::map<int, std::array<int, SRC_COUNT + 1>> key_count;   // per code: one count per route, then accepted
    bool keymon_on = false;
    mutable std::map<int, float> cell_cache;                    // digit cell width per font size

    t_clock* tick_clock = nullptr;
    t_clock* key_clock = nullptr;

    inline static GrClock* typing_owner = nullptr;   // only one clock types at a time

    ~GrClock() {
        if (typing_owner == this) typing_owner = nullptr;
        if (keymon_on) gr_keymon::stop();
        if (tick_clock) clock_free(tick_clock);
        if (key_clock) clock_free(key_clock);
    }

    // ------------------------------------------------------------------ theme
    void onTheme(const gramsci::theme::Theme& t) {
        const gramsci::transport::Look look = gramsci::transport::lookFrom(t);
        dark    = t.dark();
        c_bg    = look.bar;
        c_text  = t.text;
        c_icon  = look.icon;
        c_play  = look.play;
        c_pause = look.pause;
        c_edit  = t.accent;
        c_border = t.border;
        c_on_edit = t.onAccent;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        format = formatFromName(p.getString("format", "minsec"));
        tc_fps = std::clamp(p.getFloat("tcfps", 25.0f), 1.0f, 1000.0f);
        show_icon = p.getBool("icon", false);
        show_buttons = p.getBool("buttons", true);
        show_labels = p.getBool("labels", true);
        editable = p.getBool("editable", true);
        click_enabled = p.getBool("click", true);
        speed = p.getFloat("speed", 1.0f);
        data_fps = std::max(0.0f, p.getFloat("datafps datashutter", 10.0f));
        const float gfps = p.getFloat("guifps guishutter fps shutter", 20.0f);
        setGuiFps(gfps > 0 ? gfps : 20.0f);
        font_override = std::max(0.0f, p.getFloat("fontsize fs", 0.0f));

        applyOwnColors(p.getBool("dark", true));
        useTheme(p);
        // explicit colors win over the theme
        c_bg    = colorArg(p, "bgcolor bg", c_bg);
        c_text  = colorArg(p, "color textcolor text", c_text);
        c_icon  = colorArg(p, "iconcolor", c_icon);
        c_play  = colorArg(p, "playcolor", c_play);
        c_pause = colorArg(p, "pausecolor", c_pause);
        c_edit  = colorArg(p, "editcolor", c_edit);

        tick_clock = clock_new(this, reinterpret_cast<t_method>(&GrClock::onTick));
        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrClock::onKeyPoll));
        createInlets(3);
        createOutlets(2);
        bindExtra("#key", KEY);
        bindExtra("#keyname", KEYNAME);
        bindExtra("luakeys", LUAKEYS);

        // default size: room for the buttons and the digits of the format
        const bool bar = show_buttons && click_enabled;
        static const float kWithButtons[] = {128.0f, 144.0f, 132.0f, 164.0f};
        static const float kDigitsOnly[] = {80.0f, 96.0f, 90.0f, 112.0f};
        const float defW = (bar ? kWithButtons : kDigitsOnly)[format] + (show_icon ? 12.0f : 0.0f);
        setResizable(true, 20, 14, false);
        setSize(p.getFloat("width w", defW), p.getFloat("height h", bar ? 24.0f : 20.0f));
    }

    // ---------------------------------------------------------------- drawing
    void draw(gramsci::Graphics& g) {
        namespace tr = gramsci::transport;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const Layout L = layout();

        tr::Look look;
        look.bar = c_bg;
        look.icon = c_icon;
        look.play = c_play;
        look.pause = c_pause;
        look.radius = std::min(5.0f, H * 0.25f);
        tr::drawBar(g, 0, 0, W, H, look);
        if (!dark) {
            g.setColor(c_border.value_or(c_icon.withAlpha(0.45f)));
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, look.radius, 1.0f);
        }

        if (L.buttons) {
            tr::State st;
            st.playing = state == PLAY;
            st.paused = state == PAUSE;
            tr::drawButton(g, L.play, st, look);
            if (state != STOP) tr::drawButton(g, L.stop, st, look);
        }
        if (L.dot) {
            g.setColor(state == PLAY ? c_play : state == PAUSE ? c_pause : c_icon.withAlpha(0.45f));
            g.fillEllipse(L.dot_x, L.cy - L.dot_d * 0.5f, L.dot_d, L.dot_d);
        }

        const float boxTop = std::max(1.0f, L.cy - L.fs * 0.66f);
        const float boxBottom = std::min(H - 1.0f, L.cy + L.fs * 0.66f);
        float label_end = -1e9f;
        for (int i = 0; i < static_cast<int>(L.boxes.size()); ++i) {
            const Box& b = L.boxes[static_cast<size_t>(i)];
            const bool edited = typing && i == edit_field;
            const bool dragged = dragging && i == press_field;

            float highlight = 0.0f;                     // opacity of the edit color behind all the digits
            int marked = -1;                            // single highlighted digit (Shift drag)
            if (edited || (dragged && !drag_shift)) {
                highlight = edited && replace_on_type ? 0.65f : 0.35f;
                const float x = b.x0 - 1.5f, w = b.x1 - b.x0 + 3.0f;
                g.setColor(c_edit.withAlpha(highlight));
                g.fillRoundedRect(x, boxTop, w, boxBottom - boxTop, 3.0f);
                if (edited) {
                    g.setColor(c_edit);
                    g.strokeRoundedRect(x, boxTop, w, boxBottom - boxTop, 3.0f, 1.0f);
                }
            } else if (dragged) {                       // Shift: only the digit that gives the step
                const int k = b.ndig - 1 - powerAt(b, L.cw, last_drag_x);
                g.setColor(c_edit.withAlpha(0.65f));
                g.fillRoundedRect(b.x0 + k * L.cw, boxTop, L.cw, boxBottom - boxTop, 2.0f);
                marked = k;
            }

            if (b.f.sep) drawSeparator(g, b.f.sep, b.x0 - L.sw * 0.5f, L.cy, L.fs);

            const std::string s = edited ? buffer : fieldText(b.f, fieldValue(b.f.id, shown_s));
            const int first = b.ndig - static_cast<int>(s.size());
            for (int k = 0; k < static_cast<int>(s.size()); ++k) {
                g.setColor(digitColor(first + k == marked ? 0.65f : highlight));
                drawDigit(g, s[static_cast<size_t>(k)], b.x0 + (first + k) * L.cw, L.cw, L.cy, L.fs);
            }

            if (edited && !replace_on_type) {           // cursor under the last digit typed
                const float y = std::min(boxBottom - 1.5f, L.cy + L.fs * 0.54f);
                g.setColor(digitColor(highlight));
                g.drawLine(b.x1 - L.cw + 1.0f, y, b.x1 - 1.0f, y, std::max(1.0f, L.fs * 0.08f));
            }

            if (L.labels) {
                const float lw = textWidth(b.f.label, L.label_fs);
                const float lx = (b.x0 + b.x1 - lw) * 0.5f;
                if (lx >= label_end + 2.0f && lx >= 1.0f && lx + lw <= W - 1.0f) {
                    g.setColor(edited ? c_text : c_icon);
                    drawTextCY(g, b.f.label, lx, L.label_y, lw + L.label_fs, L.label_fs);
                    label_end = lx + lw;
                }
            }
        }
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        if (!click_enabled) return;
        confirmTyping();
        potential_drag = dragging = false;
        press_field = -1;
        const bool shift = (mods & 1) != 0;
        const Layout L = layout();

        if (L.buttons) {            // full height, half of the gap on each side
            const float half = L.button_gap * 0.5f;
            auto on = [&](const gramsci::transport::ButtonRect& b) { return x >= b.x - half && x < b.x + b.s + half; };
            const bool on_play = on(L.play), on_stop = state != STOP && on(L.stop);
            if (on_play || on_stop) {
                if (shift || on_stop) stopClock();
                else if (state == PLAY) pauseClock();
                else playClock();
                return;
            }
        }

        if (editable) {
            for (int i = 0; i < static_cast<int>(L.boxes.size()); ++i) {
                const Box& b = L.boxes[static_cast<size_t>(i)];
                if (x < b.hit0 || x >= b.hit1) continue;
                press_field = i;
                press_digits = b.ndig;
                press_shift = drag_shift = shift;
                press_y = last_drag_y = y;
                last_drag_x = x;
                drag_acc = 0.0f;
                // double click enters typing mode even if the pointer moves a little afterwards
                const bool twice = !shift && last_press_field == i && clock_gettimesince(last_press_t) < 400.0;
                last_press_t = clock_getlogicaltime();
                last_press_field = twice ? -1 : i;
                if (twice) startTyping(i);
                else potential_drag = true;
                return;
            }
        }

        if (shift) stopClock();
        else if (!L.buttons) {
            if (state == PLAY) pauseClock();
            else playClock();
        }
    }

    void mouseDragged(float x, float y, float, float, int mods) {
        if (potential_drag && std::fabs(press_y - y) > kDragThreshold) {
            dragging = true;
            potential_drag = false;
            last_press_field = -1;          // a drag is never the first half of a double click
        }
        if (!dragging) return;
        drag_shift = (mods & 1) || shift_key;
        drag_acc += last_drag_y - y;
        last_drag_y = y;
        last_drag_x = x;
        const double whole = std::trunc(static_cast<double>(drag_acc));
        drag_acc -= static_cast<float>(whole);
        if (whole != 0.0) {
            const Layout L = layout();
            if (press_field >= 0 && press_field < static_cast<int>(L.boxes.size())) {
                const Box& b = L.boxes[static_cast<size_t>(press_field)];
                double step = 1.0;
                if (drag_shift) step = std::pow(10.0, powerAt(b, L.cw, x));
                if (addUnits(b.f.id, whole * step)) emit();
            }
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseReleased(float, float, int) {
        const bool clicked = potential_drag && !dragging;
        const int field = press_field;
        potential_drag = false;
        dragging = false;
        press_field = -1;
        if (clicked) {
            if (press_shift) stopClock();
            else startTyping(field);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    // --------------------------------------------------------------- messages
    void onBang(int) { emit(); }
    void onFloat(int, float f) { setState(static_cast<int>(f)); }
    void onList(int, int argc, t_atom* argv) { if (argc >= 1 && argv[0].a_type == A_FLOAT) setState(static_cast<int>(atom_getfloat(&argv[0]))); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "play") playClock();
        else if (sel == "pause") pauseClock();
        else if (sel == "stop" || sel == "reset") stopClock();
        else if (sel == "state") setState(static_cast<int>(num(0)));
        else if (sel == "time") { setTime(num(0)); emit(); }
        else if (sel == "set") setTime(num(0));
        else if (sel == "edit") editMessage(argc, argv);
        else if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_MAIN);
        // samplerate / blocksize: accepted for compatibility with ctgui.clock, no effect (time uses Pd's logical clock)
    }

    void onInlet(int idx, t_symbol*, int argc, t_atom* argv) {
        if (idx == 1) {                                          // second inlet: silent set
            if (argc >= 1 && argv[0].a_type == A_FLOAT) setTime(atom_getfloat(&argv[0]));
        } else if (idx == 2) {                                   // third inlet: [key] or [keyname] + [pack f s]
            if (argc >= 2 && argv[1].a_type == A_SYMBOL) {
                if (argv[0].a_type == A_FLOAT) keyName(atom_getfloat(&argv[0]) != 0.0f, argv[1].a_w.w_symbol->s_name, SRC_PIN_NAME);
            } else if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                key(static_cast<int>(atom_getfloat(&argv[0])), SRC_PIN_CODE);
            }
        } else if (idx == KEY) {                                 // #key: key number (key down)
            if (argc >= 1 && argv[0].a_type == A_FLOAT) key(static_cast<int>(atom_getfloat(&argv[0])), SRC_KEY);
        } else if (idx == KEYNAME || idx == LUAKEYS) {           // (down name)
            if (argc >= 2 && argv[0].a_type == A_FLOAT && argv[1].a_type == A_SYMBOL)
                keyName(atom_getfloat(&argv[0]) != 0.0f, argv[1].a_w.w_symbol->s_name, idx == KEYNAME ? SRC_KEYNAME : SRC_LUA);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "format") {
            if (argc < 1) return false;
            cancelEditing();
            format = static_cast<Format>(gramsci::choiceIndex(argc, argv, {"minsec", "hms", "sec", "smpte"}, MINSEC));
            shown_s = seconds();
            return true;
        }
        auto color = [&](Color& c) { c = Color::fromParam(argc, argv, c); return true; };
        if (sel == "dark") {                         // back to the clock's own palette
            clearThemeName();
            applyOwnColors(argc < 1 || argv[0].a_type != A_FLOAT || atom_getfloat(&argv[0]) != 0.0f);
            return true;
        }
        if (sel == "bgcolor" || sel == "bg") return color(c_bg);
        if (sel == "color" || sel == "textcolor") return color(c_text);
        if (sel == "iconcolor") return color(c_icon);
        if (sel == "playcolor") return color(c_play);
        if (sel == "pausecolor") return color(c_pause);
        if (sel == "editcolor") return color(c_edit);

        const bool has = argc >= 1 && argv[0].a_type == A_FLOAT;
        // without a value: speed 1, tcfps 25, datafps 0
        const float v = has ? atom_getfloat(&argv[0]) : sel == "speed" ? 1.0f : sel == "tcfps" ? 25.0f : 0.0f;
        const bool on = !has || v != 0.0f;          // a switch sent without a value means "on"
        if (sel == "icon") show_icon = on;
        else if (sel == "buttons") show_buttons = on;
        else if (sel == "labels") show_labels = on;
        else if (sel == "editable") { editable = on; if (!on) cancelEditing(); }
        else if (sel == "click") { click_enabled = on; if (!on) cancelEditing(); }
        else if (sel == "speed") {
            base_s = seconds();
            t_start = clock_getlogicaltime();
            speed = v;
        }
        else if (sel == "tcfps") { cancelEditing(); tc_fps = std::clamp(v, 1.0f, 1000.0f); }
        else if (sel == "guifps" || sel == "fps" || sel == "guishutter" || sel == "shutter") { if (v > 0) setGuiFps(v); reschedule(); }
        else if (sel == "datafps" || sel == "datashutter") { data_fps = std::max(0.0f, v); reschedule(); }
        else if (!has) return false;
        else if (sel == "fontsize") font_override = std::max(0.0f, v);
        else if (sel == "width") setSize(v, static_cast<float>(height()));
        else if (sel == "height") setSize(static_cast<float>(width()), v);
        else if (sel == "size") {
            const float h = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(&argv[1]) : static_cast<float>(height());
            setSize(v, h);
        }
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) { w.msg("set", {static_cast<float>(seconds())}); }
    void presetOutput() { emit(); }

    void declareProperties(PropertyBuilder& b) {
        b.section("Time");
        b.addCombo("Format", "format", static_cast<int>(format), {"minsec", "hms", "sec", "smpte"});
        b.addFloat("Timecode fps (smpte)", "tcfps", tc_fps, 1.0f, 1000.0f);
        b.addFloat("Speed", "speed", speed, -1000.0f, 1000.0f);
        b.addFloat("Outputs per second", "datafps", data_fps, 0.0f, 1000.0f);
        b.addFloat("Redraws per second", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Interaction");
        b.addBool("Mouse control", "click", click_enabled);
        b.addBool("Transport buttons", "buttons", show_buttons);
        b.addBool("Editable fields", "editable", editable);

        b.section("Appearance");
        themeProperty(b);
        b.addInt("Width", "width", width(), 20, 4000);
        b.addInt("Height", "height", height(), 16, 2000);
        b.addFloat("Font size (0 = auto)", "fontsize", font_override, 0.0f, 400.0f);
        b.addBool("Unit labels", "labels", show_labels);
        b.addBool("State dot", "icon", show_icon);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Digits", "color", c_text.toHex().c_str());
        b.addColor("Icons and labels", "iconcolor", c_icon.toHex().c_str());
        b.addColor("Running", "playcolor", c_play.toHex().c_str());
        b.addColor("Paused", "pausecolor", c_pause.toHex().c_str());
        b.addColor("Editing", "editcolor", c_edit.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

private:
    // ------------------------------------------------------------- own colors
    void applyOwnColors(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_border.reset();
        c_on_edit.reset();
        c_bg    = dark ? Color(0, 0, 0) : Color(236, 238, 242);
        c_text  = dark ? Color(228, 232, 240) : Color(28, 30, 36);
        c_icon  = dark ? Color(150, 160, 180) : Color(82, 90, 108);
        c_play  = dark ? Color(60, 195, 120) : Color(20, 140, 80);
        c_pause = dark ? Color(225, 175, 45) : Color(185, 125, 0);
        c_edit  = Color(60, 130, 235);
    }

    // Digits over the edit highlight: with a theme, whichever ink stands out more
    gramsci::Color digitColor(float highlight) const {
        if (highlight <= 0.0f || !c_on_edit) return c_text;
        const gramsci::Color under = gramsci::Color::lerp(c_bg, c_edit, highlight);
        auto luma = [](const gramsci::Color& c) { return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b; };
        return std::fabs(luma(c_text) - luma(under)) >= std::fabs(luma(*c_on_edit) - luma(under)) ? c_text : *c_on_edit;
    }

    static Format formatFromName(const std::string& n) {
        return n == "hms" ? HMS : n == "sec" ? SEC : n == "smpte" ? SMPTE : MINSEC;
    }

    // ------------------------------------------------------------ time fields
    double resolution() const { return format == SMPTE ? static_cast<double>(tc_fps) : format == SEC ? 100.0 : 10.0; }

    // tolerance for values that went through a 32 bit float (90.7 arrives as 90.699997)
    static double slack(double t) { return 1e-6 + t * 1.2e-7; }

    int frameDigits() const {
        const int last = std::max(0, static_cast<int>(std::ceil(tc_fps)) - 1);
        return std::max(2, static_cast<int>(std::to_string(last).size()));
    }

    std::vector<Field> fields() const {
        if (format == HMS)
            return {{F_HOUR, 1, 1, 4, 0, "h"}, {F_MIN, 2, 2, 2, ':', "min"}, {F_SEC, 2, 2, 2, ':', "sec"},
                    {F_FRAC, 1, 1, 1, '.', "1/10"}};
        if (format == SEC) return {{F_SEC, 1, 4, 7, 0, "sec"}, {F_FRAC, 2, 2, 2, '.', "1/100"}};
        if (format == SMPTE) {
            const int d = frameDigits();
            return {{F_HOUR, 2, 2, 4, 0, "h"}, {F_MIN, 2, 2, 2, ':', "min"}, {F_SEC, 2, 2, 2, ':', "sec"},
                    {F_FRAC, d, d, d, ':', "frame"}};
        }
        return {{F_MIN, 2, 2, 5, 0, "min"}, {F_SEC, 2, 2, 2, '\'', "sec"}, {F_FRAC, 1, 1, 1, '.', "1/10"}};
    }

    long fieldValue(FieldId id, double t) const {
        t = std::clamp(t, 0.0, kMaxTime);
        const double eps = slack(t);
        const long whole = static_cast<long>(std::floor(t + eps));
        if (id == F_HOUR) return whole / 3600;
        if (id == F_MIN) return format == MINSEC ? whole / 60 : (whole / 60) % 60;
        if (id == F_SEC) return format == SEC ? whole : whole % 60;
        const double res = resolution();
        const long f = static_cast<long>(std::floor((t - static_cast<double>(whole) + eps) * res));
        return std::clamp(f, 0L, static_cast<long>(std::ceil(res)) - 1);
    }

    double unitSeconds(FieldId id) const {
        return id == F_HOUR ? 3600.0 : id == F_MIN ? 60.0 : id == F_SEC ? 1.0 : 1.0 / resolution();
    }

    static std::string fieldText(const Field& f, long v) {
        char b[32];
        std::snprintf(b, sizeof(b), "%0*ld", f.pad, v);
        return b;
    }

    // Moves one field by n units, carrying into the others; the fields below keep their value
    bool addUnits(FieldId id, double n) {
        const double t = seconds(), unit = unitSeconds(id);
        if (n < 0) n = std::max(n, -std::floor((t + slack(t)) / unit));
        else n = std::min(n, std::floor((kMaxTime - t) / unit));
        if (n == 0.0) return false;
        moveTo(t + n * unit);
        return true;
    }

    // Replaces the value of one field (too large values carry)
    void setField(FieldId id, long v) {
        const double t = seconds();
        if (id == F_FRAC) moveTo(std::floor(t + slack(t)) + static_cast<double>(v) / resolution());
        else moveTo(t + static_cast<double>(v - fieldValue(id, t)) * unitSeconds(id));
    }

    // ----------------------------------------------------------------- layout
    // width of the widest digit at this size (measured once per size)
    float digitCell(float fs) const {
        if (isPlugDataBackend()) return fs * 0.62f;
        float& cell = cell_cache[static_cast<int>(fs * 4.0f)];
        if (cell <= 0.0f) {
            for (char c = '0'; c <= '9'; ++c) cell = std::max(cell, textWidth(std::string(1, c), fs));
            if (vectorText()) cell += std::max(0.6f, fs * 0.04f);
        }
        return cell;
    }

    float sepCell(float fs) const { return std::max(vectorText() ? 4.0f : 5.0f, fs * 0.34f); }

    float digitsWidth(const std::vector<Box>& boxes, float fs) const {
        const float cw = digitCell(fs), sw = sepCell(fs);
        float w = 0.0f;
        for (const auto& b : boxes) w += b.ndig * cw + (b.f.sep ? sw : 0.0f);
        return w;
    }

    Layout layout() const {
        namespace tr = gramsci::transport;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        Layout L;
        int i = 0;
        for (const Field& f : fields()) {
            Box b;
            b.f = f;
            b.ndig = std::max(f.cells, static_cast<int>(fieldText(f, fieldValue(f.id, shown_s)).size()));
            if (typing && i == edit_field) b.ndig = std::max(b.ndig, static_cast<int>(buffer.size()));
            L.boxes.push_back(b);
            ++i;
        }

        L.labels = show_labels && H >= 34.0f;
        const bool bitmap = !vectorText();
        float want = font_override > 0.0f ? std::max(4.0f, font_override)
                                          : std::floor(std::min(H * (L.labels ? 0.52f : 0.66f), 120.0f));
        if (bitmap) want = std::max(8.0f, std::floor(want / 8.0f) * 8.0f);   // crisp bitmap font steps

        // Buttons: normal size, then compact, then none (very narrow boxes)
        const bool wanted = show_buttons && click_enabled;
        const float m = std::clamp(std::round(H * 0.18f), 3.0f, 8.0f);
        float area_x = 0.0f, area_w = 0.0f, fs = want;
        for (int pass = wanted ? 0 : 2; pass < 3; ++pass) {
            const float margin = pass == 0 ? m : 3.0f;
            const float bs = pass == 0 ? std::clamp(std::round(H * 0.65f), 10.0f, 26.0f) : 10.0f;
            const float gap = pass == 0 ? std::max(5.0f, std::round(bs * 0.4f)) : 3.0f;
            float x = margin;
            L.buttons = pass < 2;
            if (L.buttons) {
                const float y = std::floor((H - bs) * 0.5f);
                L.play = {tr::Button::Play, x + 1.0f, y, bs, true};
                L.stop = {tr::Button::Stop, x + 1.0f + bs + gap, y, bs, true};
                L.button_gap = gap;
                x = L.stop.x + bs + gap + (pass == 0 ? 2.0f : 1.0f);
            }
            L.dot = show_icon;
            if (L.dot) {
                L.dot_d = std::clamp(std::round(H * 0.24f), 4.0f, 10.0f);
                L.dot_x = x;
                x += L.dot_d + std::max(3.0f, m * 0.8f);
            }
            area_x = x;
            area_w = std::max(1.0f, W - x - margin);
            fs = want;
            if (font_override > 0.0f) {
                if (digitsWidth(L.boxes, fs) <= area_w) break;
            } else {
                const float step = bitmap ? 8.0f : 0.5f, lowest = bitmap ? 8.0f : 6.0f;
                while (fs > lowest && digitsWidth(L.boxes, fs) > area_w) fs = std::max(lowest, fs - step);
                if (fs >= 8.0f && digitsWidth(L.boxes, fs) <= area_w) break;
            }
        }
        L.fs = fs;
        L.cw = digitCell(fs);
        L.sw = sepCell(fs);

        L.label_fs = std::clamp(std::floor(fs * 0.38f), 8.0f, 13.0f);
        if (L.labels) {
            const float block = fs * 1.05f + L.label_fs;
            L.cy = std::round(std::max(fs * 0.5f, (H - block) * 0.5f + fs * 0.42f));
            L.label_y = std::min(H - L.label_fs * 0.5f - 1.0f, L.cy + fs * 0.64f + L.label_fs * 0.55f);
        } else {
            L.cy = H * 0.5f;
        }

        // Centred on the reserved cells; extra digits grow to the left, so the others stay in place
        std::vector<Box> reserved = L.boxes;
        for (auto& b : reserved) b.ndig = b.f.cells;
        const float actual = digitsWidth(L.boxes, fs), nominal = digitsWidth(reserved, fs);
        float right = area_x + (area_w + nominal) * 0.5f;
        right = std::max(right, area_x + actual);
        right = std::min(right, area_x + std::max(area_w, actual));
        float x = std::round(right - actual);
        for (auto& b : L.boxes) {
            if (b.f.sep) x += L.sw;
            b.x0 = x;
            x += b.ndig * L.cw;
            b.x1 = x;
        }
        const size_t n = L.boxes.size();
        for (size_t k = 0; k < n; ++k) {
            L.boxes[k].hit0 = k == 0 ? L.boxes[k].x0 - L.cw * 0.5f : (L.boxes[k - 1].x1 + L.boxes[k].x0) * 0.5f;
            L.boxes[k].hit1 = k + 1 == n ? L.boxes[k].x1 + L.cw * 0.6f : (L.boxes[k].x1 + L.boxes[k + 1].x0) * 0.5f;
        }
        return L;
    }

    // Shift+drag: power of ten of the digit under the pointer. Counted from the right edge (which does not
    // move) and limited to the digits shown at the click, so the step holds while the number grows.
    int powerAt(const Box& b, float cw, float x) const {
        return std::clamp(static_cast<int>(std::floor((b.x1 - x) / std::max(1.0f, cw))), 0,
                          std::min(press_digits, b.ndig) - 1);
    }

    void drawDigit(gramsci::Graphics& g, char c, float x, float cw, float cy, float fs) const {
        const std::string s(1, c);
        float gx = x + (cw - textWidth(s, fs)) * 0.5f;
        if (isPlugDataBackend() && c == '1') gx += fs * 0.08f;     // narrow digit in PlugData's font
        if (!vectorText()) gx = x;
        drawTextCY(g, s, gx, cy, fs * 1.5f, fs);
    }

    // Separators are drawn, so they sit at the same height with any font
    void drawSeparator(gramsci::Graphics& g, char sep, float x, float cy, float fs) const {
        const float d = std::max(1.5f, fs * 0.12f);
        g.setColor(c_icon);
        if (sep == ':') {
            g.fillEllipse(x - d * 0.5f, cy - fs * 0.17f - d * 0.5f, d, d);
            g.fillEllipse(x - d * 0.5f, cy + fs * 0.19f - d * 0.5f, d, d);
        } else if (sep == '.') {
            g.fillEllipse(x - d * 0.5f, cy + fs * 0.36f - d * 0.75f, d, d);
        } else {
            g.drawLine(x, cy - fs * 0.32f, x, cy - fs * 0.12f, std::max(1.2f, fs * 0.09f));
        }
    }

    // ----------------------------------------------------------------- typing
    void editMessage(int argc, t_atom* argv) {
        if (!editable) return;
        FieldId id = F_SEC;
        if (argc >= 1 && argv[0].a_type == A_SYMBOL) {
            const std::string n = argv[0].a_w.w_symbol->s_name;
            if (n == "h" || n == "hours" || n == "hour") id = F_HOUR;
            else if (n == "min" || n == "minutes") id = F_MIN;
            else if (n == "frac" || n == "frames" || n == "frame" || n == "fr") id = F_FRAC;
            else if (n != "sec" && n != "seconds") { pd_error(this, "gr.clock: edit: unknown field '%s'", n.c_str()); return; }
        }
        const auto f = fields();
        for (int i = 0; i < static_cast<int>(f.size()); ++i) {
            if (f[static_cast<size_t>(i)].id != id) continue;
            if (typing) confirmTyping();
            startTyping(i);
            return;
        }
        pd_error(this, "gr.clock: edit: this format has no such field");
    }

    void startTyping(int field) {
        const auto f = fields();
        if (field < 0 || field >= static_cast<int>(f.size())) return;
        if (typing_owner && typing_owner != this) {
            GrClock* prev = typing_owner;
            gramsci::StateLock lk(prev->stateMutex());
            if (prev->typing) prev->confirmTyping();
        }
        typing_owner = this;
        typing = true;
        edit_field = field;
        shown_s = seconds();
        buffer = fieldText(f[static_cast<size_t>(field)], fieldValue(f[static_cast<size_t>(field)].id, shown_s));
        replace_on_type = true;
        startKeyCapture();
        repaint(gramsci::LAYER_MAIN);
    }

    // Leaves typing mode; returns the field that was being edited
    int endTyping() {
        const int field = edit_field;
        typing = false;
        edit_field = -1;
        stopKeyCapture();
        if (typing_owner == this) typing_owner = nullptr;
        repaint(gramsci::LAYER_MAIN);
        return field;
    }

    void confirmTyping() {
        if (!typing) return;
        const bool changed = !replace_on_type && !buffer.empty();    // untouched: the time keeps running
        const long v = changed ? std::strtol(buffer.c_str(), nullptr, 10) : 0;
        const int field = endTyping();
        const auto f = fields();
        if (changed && field >= 0 && field < static_cast<int>(f.size())) {
            setField(f[static_cast<size_t>(field)].id, v);
            emit();
        }
    }

    void cancelTyping() { if (typing) endTyping(); }

    // typing and dragging refer to a field of the current format
    void cancelEditing() {
        cancelTyping();
        dragging = potential_drag = false;
        press_field = last_press_field = -1;
    }

    void startKeyCapture() {
        if (keymon_on || !needsKeyCapture()) return;
        keymon_on = true;
        gr_keymon::start();
        clock_delay(key_clock, 15.0);
    }

    void stopKeyCapture() {
        if (!keymon_on) return;
        keymon_on = false;
        gr_keymon::stop();
        clock_unset(key_clock);
    }

    static void onKeyPoll(GrClock* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->keymon_on) return;
        int code;
        while (self->keymon_on && gr_keymon::pop(code)) {
            self->key_time = -1.0;                       // each queued event is a separate press
            self->key(code, SRC_NATIVE);
        }
        if (self->keymon_on) clock_delay(self->key_clock, 15.0);
    }

    // One key press. The same press delivered by several routes in the same logical instant counts once.
    void key(int code, int source) {
        if (code == 13) code = 10;
        if (code == 127) code = 8;
        const bool digit = code >= '0' && code <= '9';
        if (!digit && code != 10 && code != 27 && code != 8) return;
        const double now = clock_getlogicaltime();
        if (now != key_time) { key_count.clear(); key_time = now; }
        auto& c = key_count[code];
        if (++c[static_cast<size_t>(source)] <= c[SRC_COUNT]) return;
        c[SRC_COUNT] = c[static_cast<size_t>(source)];
        if (!typing) return;
        if (code == 10) confirmTyping();
        else if (code == 27) cancelTyping();
        else if (code == 8) {
            if (replace_on_type) { buffer.clear(); replace_on_type = false; }
            else if (!buffer.empty()) buffer.pop_back();
            repaint(gramsci::LAYER_MAIN);
        } else {
            const auto f = fields();
            if (edit_field < 0 || edit_field >= static_cast<int>(f.size())) return;
            if (replace_on_type) { buffer.clear(); replace_on_type = false; }
            buffer += static_cast<char>(code);
            const size_t limit = static_cast<size_t>(f[static_cast<size_t>(edit_field)].max_digits);
            if (buffer.size() > limit) buffer.erase(0, buffer.size() - limit);
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void keyName(bool down, const std::string& n, int source) {
        if (n == "Shift_L" || n == "Shift_R") { shift_key = down; return; }
        if (!down) return;
        int code = 0;
        if (n == "Return" || n == "Enter" || n == "KP_Enter") code = 10;
        else if (n == "Escape") code = 27;
        else if (n == "BackSpace" || n == "Delete") code = 8;
        else if (n.size() == 1 && std::isdigit(static_cast<unsigned char>(n[0]))) code = n[0];
        else if (n.size() == 4 && n.rfind("KP_", 0) == 0 && std::isdigit(static_cast<unsigned char>(n[3]))) code = n[3];
        if (code) key(code, source);
    }

    // ---------------------------------------------------------------- control
    double seconds() const {
        const double t = base_s + (state == PLAY ? clock_gettimesince(t_start) / 1000.0 * speed : 0.0);
        return std::clamp(t, 0.0, kMaxTime);
    }

    void setState(int s) {
        if (s == 0) stopClock();
        else if (s == 1) playClock();
        else if (s == 2) pauseClock();
    }

    void playClock() {
        if (state == PLAY) return;
        t_start = clock_getlogicaltime();
        state = PLAY;
        shown_s = seconds();
        repaint(gramsci::LAYER_MAIN);
        clock_delay(tick_clock, 0.0);
    }

    void pauseClock() {
        base_s = seconds();
        state = PAUSE;
        clock_unset(tick_clock);
        shown_s = base_s;
        repaint(gramsci::LAYER_MAIN);
    }

    void stopClock() {
        cancelTyping();
        state = STOP;
        base_s = 0.0;
        clock_unset(tick_clock);
        shown_s = 0.0;
        repaint(gramsci::LAYER_MAIN);
        emit();
    }

    void moveTo(double t) {
        base_s = std::clamp(t, 0.0, kMaxTime);
        if (state == PLAY) t_start = clock_getlogicaltime();
        shown_s = base_s;
        repaint(gramsci::LAYER_MAIN);
    }

    // time set from outside: a field being typed shows the new value
    void setTime(float t) {
        moveTo(static_cast<double>(t));
        const auto f = fields();
        if (typing && edit_field >= 0 && edit_field < static_cast<int>(f.size())) {
            const Field& fd = f[static_cast<size_t>(edit_field)];
            buffer = fieldText(fd, fieldValue(fd.id, shown_s));
            replace_on_type = true;
        }
    }

    void emit() {
        const double s = seconds();
        last_out_t = clock_getlogicaltime();
        outletFloat(1, static_cast<float>(s));
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(std::floor(s / 60.0)));
        SETFLOAT(&a[1], static_cast<t_float>(std::fmod(s, 60.0)));
        outletList(0, 2, a);
    }

    // next tick: the next redraw or the next output, whichever comes first
    void reschedule() {
        if (state != PLAY) return;
        double delay = 1000.0 / static_cast<double>(guiFps());
        if (data_fps > 0.0f)
            delay = std::min(delay, std::max(0.1, 1000.0 / data_fps - clock_gettimesince(last_out_t)));
        clock_delay(tick_clock, delay);
    }

    static void onTick(GrClock* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->state != PLAY) return;
        self->shown_s = self->seconds();
        self->repaint(gramsci::LAYER_MAIN);
        if (self->data_fps <= 0.0f ||
            clock_gettimesince(self->last_out_t) >= 1000.0 / static_cast<double>(self->data_fps) - 0.01)
            self->emit();
        self->reschedule();
    }
};

extern "C" void setup_gr0x2eclock(void) {
    GrClock::registerClass("gr.clock");
}
