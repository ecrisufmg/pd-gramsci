/**
 * @file numbox.cpp
 * @brief gr.numbox - number box: drag to change, shift-drag for per-digit precision, click to type
 *
 * - Drag up/down: 1 pixel = 1 unit. With Shift, the step is the power of ten of the digit
 *   clicked (highlighted). That decimal place stays chosen until the button is released, wherever
 *   the pointer goes; the first move cuts the value there, so the places to its right are zero.
 * - Editing: the number starts selected. Left goes to the first digit, Right to the last one; then
 *   Left/Right move, Home/End jump to the first / last digit. The next key replaces the chosen digit;
 *   Right past the last one appends. Command+arrow (Control on Windows and Linux) jumps like Home/End.
 *   "." on the last digit takes its place and waits for decimals; a "." left at the end is ignored.
 * - While editing, Up/Down add 1, Shift+Up/Down add @bigstep (10), Alt/Option+Up/Down add
 *   @smallstep (0.1). The new value goes out at once.
 * - The number is shown with up to @digits digits (1..9), never rounded for display, and without
 *   trailing zeros unless @zeros 1 asks for them.
 *   @quantize off|truncate|round with @decimals n changes what is shown and sent.
 * - Click without dragging: typing mode (digits . - e E, Enter confirms, Esc cancels,
 *   Backspace deletes). Keys come from Pd's #key/#keyname (and "luakeys" in PlugData).
 * - Keys: a [key] object connected to the THIRD inlet works everywhere (PlugData 0.9.3 only delivers
 *   keys to real [key]/[keyname] objects). Newer PlugData and Pd Vanilla are also heard directly
 *   through #key/#keyname. One [key] can feed several numboxes: only the one in typing mode reacts. A key
 *   that arrives by both routes in the same instant is typed once.
 * - PlugData on macOS: while typing the object captures the keyboard itself (AppKit key monitor,
 *   gr_keymon.h), so no [key] is needed. A [key] on the third inlet remains the portable fallback.
 * - @nativeeditor 1 (needs a PlugData with the text-editor API, docs/proposta-roda-do-mouse-plugdata.md):
 *   entering typing mode asks PlugData for a native text field over the object (like [messbox]); the result comes back as
 *   the message "textedited <text> <committed>". Without the API nothing happens and the keys above are used.
 * - Message "edit" enters typing mode without the mouse; @verbose 1 posts key events to the console.
 * - Inlet 0: float / list "value [ms easing p1 p2]" (interpolated), set, min, max, linems, linegrain, easing,
 *   guifps, datafps, fontsize, dark, bgcolor, color, bordercolor, activecolor, highlightcolor, nativeeditor,
 *   verbose, debug (all of them also in the properties panel).
 *   Inlet 1: float sets the value silently.   Outlet: value.
 */

#include "gramsci.hpp"
#include "gr_keymon.h"
#include "gr_numedit.h"
#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#endif

class GrNumbox : public gramsci::Object<GrNumbox>, public gramsci::NumEdit {
public:
    static constexpr bool hasLoadbang() { return true; }
    float font_override = 0.0f;

    gramsci::Color c_bg, c_text, c_border, c_active, c_highlight;

    // interaction
    bool dragging = false, potential_drag = false;
    float last_drag_x = 0.0f, last_drag_y = 0.0f;
    bool typing = false;
    bool shift_down = false;                  // fine steps in the current drag
    bool shift_key = false;                   // Shift held, as reported by #keyname
    bool alt_key = false;                     // Alt / Option held, the same way
    bool command_key = false;                 // Command (macOS) / Control
    bool key_consumed = false;
    // last key press not yet matched by its copy from the other route (see duplicateKey)
    int echo_route = 0, echo_code = 0;
    double echo_time = 0.0;
    bool echo_used = false;
    bool keymon_on = false;                   // AppKit key capture active (PlugData on macOS)
    t_clock* key_clock = nullptr;
    bool use_native_editor = false;           // @nativeeditor 1: ask PlugData for its native text field instead
    bool native_editor = false;               // a PlugData native text field was requested
    bool verbose = false;
    bool debug = false;                       // @debug 1: show event counters in the box
    bool dark = false;
    int n_press = 0, n_release = 0, n_drag = 0, n_key = 0, n_keyname = 0;
    double last_press_t = -1e9;

    // line engine
    t_clock* line_clock = nullptr;
    bool line_running = false;
    float line_start = 0.0f, line_target = 0.0f;
    int line_total = 1, line_tick = 0;
    std::string line_easing = "linear";
    float line_p1 = 0.0f, line_p2 = 0.0f;
    float line_grain = 20.0f, default_line_ms = 0.0f;
    std::string default_easing = "linear";

    // output throttle
    float data_fps = 0.0f;
    t_clock* data_clock = nullptr;
    bool data_clock_running = false, data_pending = false;

    inline static GrNumbox* typing_owner = nullptr;   // only one numbox types at a time

    ~GrNumbox() {
        stopRenderWorker();     // before the members it draws from are destroyed
        if (typing_owner == this) typing_owner = nullptr;
        if (keymon_on) gr_keymon::stop();
        if (key_clock) clock_free(key_clock);
        if (line_clock) clock_free(line_clock);
        if (data_clock) clock_free(data_clock);
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        float w = p.getFloat("width w", 52.0f);
        float h = p.getFloat("height h", 20.0f);
        verbose = p.getBool("verbose verb", false);
        debug = p.getBool("debug", false);
        use_native_editor = p.getBool("nativeeditor", false);
        font_override = p.getFloat("fontsize size", 0.0f);
        min_val = p.getFloat("min minimum", -1e9f);
        max_val = p.getFloat("max maximum", 1e9f);
        value = limit(p.getPositionalFloat(0, p.getFloat("value init", 0.0f)));
        digits = std::clamp(static_cast<int>(p.getFloat("digits", 7.0f)), 1, 9);
        decimals = std::clamp(static_cast<int>(p.getFloat("decimals", 2.0f)), 0, 8);
        zeros = p.getBool("zeros", false);
        big_step = p.getFloat("bigstep", 10.0f);
        small_step = p.getFloat("smallstep", 0.1f);
        quantize = quantizeIndex(p.getString("quantize", "off"));

        setGuiFps(std::max(1.0f, p.getFloat("guifps guishutter fps shutter", 20.0f)));
        data_fps = std::max(0.0f, p.getFloat("datafps datashutter", 0.0f));
        line_grain = std::max(1.0f, p.getFloat("linegrain", 20.0f));
        default_line_ms = std::max(0.0f, p.getFloat("linems", 0.0f));
        default_easing = easingName(p.getText("reasing curve easing", "linear"));     // a name or a power

        applyTheme(p.getBool("dark", false));
        useTheme(p);
        c_bg     = colorArg(p, "bgcolor bg", c_bg);
        c_text   = colorArg(p, "color textcolor fg", c_text);
        c_border = colorArg(p, "bordercolor border", c_border);
        c_active = colorArg(p, "activecolor", c_active);
        c_highlight = colorArg(p, "highlightcolor", c_highlight);

        line_clock = clock_new(this, reinterpret_cast<t_method>(&GrNumbox::onLineTick));
        data_clock = clock_new(this, reinterpret_cast<t_method>(&GrNumbox::onDataTick));
        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrNumbox::onKeyPoll));

        createInlets(1);
        createOutlets(1);
        bindExtra("#key", KEY);
        bindExtra("#keyname", KEYNAME);
        bindExtra("luakeys", LUAKEYS);

        setResizable(true, 20, 14, false);
        setSize(w, h);
    }

    // ---------------------------------------------------------------- drawing
    float fitFont(const std::string& text) const {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        float fs = font_override > 0.0f ? font_override : std::min(H * 0.62f, 40.0f);
        const bool bitmap = !vectorText();
        if (bitmap && font_override <= 0.0f) fs = fs >= 24.0f ? 24.0f : fs >= 16.0f ? 16.0f : 8.0f;
        if (font_override <= 0.0f) {
            while (fs > 8.0f && advance(text, fs) > W - 8.0f) fs -= bitmap ? 8.0f : 1.0f;
        }
        return std::max(8.0f, fs);
    }

    float charAdv(char c, float fs) const { return c == '.' ? charWidth(fs) * 0.55f : charWidth(fs); }

    float advance(const std::string& t, float fs) const {
        float a = 0.0f;
        for (char c : t) a += charAdv(c, fs);
        return a;
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(typing ? c_active : c_border);
        g.fillRoundedRect(0, 0, W, H, 2.0f);
        g.setColor(c_bg);
        g.fillRoundedRect(1, 1, W - 2.0f, H - 2.0f, 2.0f);

        std::string text;
        int hl = -1;                 // index of highlighted char
        std::string shownDigits;
        if (typing) {
            text = buffer;
            hl = replace_on_type || caret >= static_cast<int>(buffer.size()) ? -1 : caret;
        } else {
            text = display();
            if (locked && (dragging || potential_drag)) hl = indexOfPower(text, lock_power);
        }

        if (debug) {
            char b[64];
            std::snprintf(b, sizeof(b), "p%d r%d d%d k%d n%d %c", n_press, n_release, n_drag, n_key, n_keyname, typing ? 'T' : '-');
            text = b;
            hl = -1;
        }
        const float fs = fitFont(text.empty() ? "0" : text);
        const float cy = H * 0.5f;
        float x = 4.0f;
        const float top = cy - fs * 0.5f;
        int first = 0;                    // while typing, scroll so that the caret stays visible
        if (typing)
            while (first < caret && advance(text.substr(first, static_cast<size_t>(caret - first + 1)), fs) > W - 10.0f) ++first;
        for (int i = first; i < static_cast<int>(text.size()); ++i) {
            const float a = charAdv(text[i], fs);
            if (x + a > W - 2.0f) {           // too narrow: cut, never round, and say so
                g.setColor(c_highlight);
                g.fillRect(W - 4.0f, 3.0f, 2.0f, H - 6.0f);
                break;
            }
            if (i == hl || (typing && replace_on_type)) { g.setColor(c_highlight); g.fillRect(x, top, a, fs); }
            g.setColor(c_text);
            drawTextCY(g, std::string(1, text[i]), x, cy, a + 2.0f, fs);
            x += a;
        }
        if (typing && !replace_on_type && caret >= static_cast<int>(buffer.size()) && x + 2.0f < W) {   // appending
            g.setColor(c_highlight);
            g.fillRect(x, top, std::min(charWidth(fs), W - x - 2.0f), fs);
        }
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        ++n_press;
        stopLine();
        dragging = false;
        last_drag_x = x;
        last_drag_y = y;
        // where the click reports the modifiers it is authoritative: forget a Shift whose release was lost
        bool mods_known = !isPlugDataBackend();
#ifdef __APPLE__
        mods_known = true;
#endif
        if (mods_known && !(mods & 1)) shift_key = false;
        shift_down = (mods & 1) || shift_key;
        if (typing) confirmTyping();
        locked = false;
        if (shift_down) lockDigit(x);
        // double-click always enters typing mode, even if the pointer jitters during a single click
        const double now = clock_getlogicaltime();
        const bool dbl = clock_gettimesince(last_press_t) < 400.0;
        last_press_t = now;
        if (dbl) { startTyping(); potential_drag = false; repaint(gramsci::LAYER_MAIN); return; }
        potential_drag = true;
    }

    void lockDigit(float x) {
        lock(powerAt(x));
    }

    void mouseDragged(float x, float y, float, float, int mods) {
        ++n_drag;
        shift_down = (mods & 1) || shift_key;
        if (potential_drag && std::fabs(last_drag_y - y) > 4.0f) { dragging = true; potential_drag = false; }
        if (!dragging) return;
        const float dy = last_drag_y - y;
        if (shift_down && !locked) lockDigit(x);
        if (locked) {
            dragLocked(dy);
        } else {
            value = limit(value + dy);
        }
        last_drag_x = x;
        last_drag_y = y;
        output();
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseReleased(float, float, int) {
        ++n_release;
        if (potential_drag && !dragging) startTyping();
        dragging = false;
        potential_drag = false;
        locked = false;
        repaint(gramsci::LAYER_MAIN);
    }

    // --------------------------------------------------------------- messages
    void onBang(int) { output(); }

    void onFloat(int, float f) {
        if (default_line_ms > 0.0f) { startLine(f, default_line_ms, default_easing, 0, 0); return; }
        stopLine();
        setValue(f);
        output();
    }

    void onList(int, int argc, t_atom* argv) {
        if (argc < 1 || argv[0].a_type != A_FLOAT) return;
        float target = atom_getfloat(&argv[0]);
        float ms = (argc >= 2 && argv[1].a_type == A_FLOAT) ? atom_getfloat(&argv[1]) : default_line_ms;
        if (ms > 0.0f) {
            std::string e = argc >= 3 ? easingName(atomText(argv[2])) : default_easing;
            float p1 = (argc >= 4 && argv[3].a_type == A_FLOAT) ? atom_getfloat(&argv[3]) : 0.0f;
            float p2 = (argc >= 5 && argv[4].a_type == A_FLOAT) ? atom_getfloat(&argv[4]) : 0.0f;
            startLine(target, ms, e, p1, p2);
        } else {
            onFloat(0, target);
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "set") { stopLine(); setValue(num(0)); }
        else if (sel == "key") { handleKeyInput(argc, argv); }
        else if (sel == "textedited") {                    // answer of PlugData's native text field
            native_editor = false;
            if (!typing) return;
            const std::string text = argc >= 1 ? atomText(argv[0]) : "";
            const bool committed = num(1) != 0.0f;
            if (verbose) post("gr.numbox: textedited '%s' committed=%d", text.c_str(), committed ? 1 : 0);
            if (committed) { if (text != buffer) { buffer = text; replace_on_type = false; edited = true; } confirmTyping(); }
            else cancelTyping();
        }
        else if (sel == "edit") { startTyping(); repaint(gramsci::LAYER_MAIN); }   // enter typing mode from a message
        else if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_MAIN);
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "min") { min_val = num(0, min_val); setValue(value); }
        else if (sel == "max") { max_val = num(0, max_val); setValue(value); }
        else if (sel == "digits") digits = std::clamp(static_cast<int>(num(0, 7)), 1, 9);
        else if (sel == "bigstep") big_step = num(0, big_step);
        else if (sel == "smallstep") small_step = num(0, small_step);
        else if (sel == "zeros") zeros = num(0, 1) != 0.0f;
        else if (sel == "decimals") decimals = std::clamp(static_cast<int>(num(0, 2)), 0, 8);
        else if (sel == "quantize") quantize = (argc && argv[0].a_type == A_FLOAT) ? std::clamp(static_cast<int>(num(0)), 0, 2)
                                                                                 : quantizeIndex(gramsci::atomsToText(argc, argv));
        else if (sel == "linems") default_line_ms = std::max(0.0f, num(0));
        else if (sel == "linegrain") line_grain = std::max(1.0f, num(0, 20.0f));
        else if (sel == "easing" || sel == "curve" || sel == "reasing") default_easing = easingName(gramsci::atomsToText(argc, argv));
        else if (sel == "guifps" || sel == "fps") { if (num(0) > 0) setGuiFps(num(0)); }
        else if (sel == "datafps") data_fps = std::max(0.0f, num(0));
        else if (sel == "fontsize") font_override = std::max(0.0f, num(0));
        else if (sel == "dark") {
            clearThemeName();
            applyTheme(num(0, 1) != 0.0f);
        }
        else if (sel == "bgcolor" || sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "color" || sel == "textcolor" || sel == "fg") c_text = Color::fromParam(argc, argv, c_text);
        else if (sel == "bordercolor" || sel == "border") c_border = Color::fromParam(argc, argv, c_border);
        else if (sel == "activecolor") c_active = Color::fromParam(argc, argv, c_active);
        else if (sel == "highlightcolor") c_highlight = Color::fromParam(argc, argv, c_highlight);
        else if (sel == "nativeeditor") use_native_editor = num(0, 1) != 0.0f;
        else if (sel == "verbose") verbose = num(0, 1) != 0.0f;
        else if (sel == "debug") debug = num(0, 1) != 0.0f;
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) { w.msg("set", {value}); }
    void presetOutput() {
        data_pending = false;      // the recalled value goes out now, whatever the output rate
        outletFloat(0, outValue());
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Value");
        b.addFloat("Minimum", "min", min_val, -1e9f, 1e9f);
        b.addFloat("Maximum", "max", max_val, -1e9f, 1e9f);

        b.addInt("Digits shown", "digits", digits, 1, 9);
        b.addFloat("Step of Shift + Up/Down", "bigstep", big_step, 0.0f, 1e9f);
        b.addFloat("Step of Alt/Option + Up/Down", "smallstep", small_step, 0.0f, 1e9f);
        b.addBool("Show trailing zeros", "zeros", zeros);
        b.addCombo("Limit decimals (shown and sent)", "quantize", quantize, {"off", "truncate", "round"});
        b.addInt("Decimals kept", "decimals", decimals, 0, 8);

        b.section("Ramps");
        b.addFloat("Default ramp time (ms)", "linems", default_line_ms, 0.0f, 1e7f);
        b.addFloat("Ramp grain (ms)", "linegrain", line_grain, 1.0f, 1e6f);
        b.addText("Easing", "easing", default_easing.c_str());

        b.section("Refresh");
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);
        b.addFloat("Output limit (per s, 0 = none)", "datafps", data_fps, 0.0f, 10000.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addFloat("Font size (0 = auto)", "fontsize", font_override, 0.0f, 200.0f);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Number", "color", c_text.toHex().c_str());
        b.addColor("Border", "bordercolor", c_border.toHex().c_str());
        b.addColor("Border while typing", "activecolor", c_active.toHex().c_str());
        b.addColor("Digit highlight", "highlightcolor", c_highlight.toHex().c_str());

        b.section("Keyboard");
        b.addBool("plugdata native text field", "nativeeditor", use_native_editor);
        b.addBool("Print key events", "verbose", verbose);
        b.addBool("Show event counters", "debug", debug);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    enum { KEY = 100, KEYNAME = 101, LUAKEYS = 102 };

    void handleKeyInput(int argc, t_atom* argv) {
        if (argc >= 2) {                                    // (down name) from [keyname] + [pack f s]
            ++n_keyname;
            if (debug) repaint(gramsci::LAYER_MAIN);
            if (argv[0].a_type != A_FLOAT) return;
            const bool down = atom_getfloat(&argv[0]) != 0.0f;
            const std::string name = atomText(argv[1]);
            if (name == "Shift_L" || name == "Shift_R") { shift_key = down; return; }
            if (name == "Alt_L" || name == "Alt_R" || name == "Option_L" || name == "Option_R") { alt_key = down; return; }
            if (name == "Control_L" || name == "Control_R" || name == "Command" ||
#ifdef __APPLE__
                name == "Meta_L" || name == "Meta_R" ||
#endif
                name == "Command_L" || name == "Command_R") { command_key = down; return; }
            if (!down) return;
            const int code = nameCode(name);
            if (code == 0 || !duplicateKey(INLET, code)) { keyName(name); echo_used = true; }
        } else if (argc >= 1 && argv[0].a_type == A_FLOAT) {
            ++n_key;
            if (debug) repaint(gramsci::LAYER_MAIN);
            const int code = static_cast<int>(atom_getfloat(&argv[0]));
            if (verbose) post("gr.numbox: key %d (typing=%d)", code, typing ? 1 : 0);
            if (!duplicateKey(INLET, code)) echo_used = keyCode(code);
        }
    }

    void onInlet(int idx, t_symbol*, int argc, t_atom* argv) {
        if (idx == KEY) {                                 // #key: key number (key down)
            ++n_key;
            if (debug) repaint(gramsci::LAYER_MAIN);     // typing repaints by itself
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                const int code = static_cast<int>(atom_getfloat(&argv[0]));
                if (verbose) post("gr.numbox: #key %d (typing=%d)", code, typing ? 1 : 0);
                if (duplicateKey(HASH, code)) key_consumed = echo_used;     // typed by the third inlet
                else key_consumed = echo_used = typing && keyCode(code);
            }
        } else if (idx == KEYNAME || idx == LUAKEYS) {    // (down name)
            if (argc < 2 || argv[0].a_type != A_FLOAT) return;
            const bool down = atom_getfloat(&argv[0]) != 0.0f;
            const std::string name = atomText(argv[1]);
            ++n_keyname;
            if (debug) repaint(gramsci::LAYER_MAIN);
            if (verbose && down) post("gr.numbox: keyname %s (typing=%d)", name.c_str(), typing ? 1 : 0);
            if (name == "Shift_L" || name == "Shift_R") { shift_key = down; return; }
                if (name == "Alt_L" || name == "Alt_R" || name == "Option_L" || name == "Option_R") { alt_key = down; return; }
                if (name == "Control_L" || name == "Control_R" || name == "Command" ||
#ifdef __APPLE__
                    name == "Meta_L" || name == "Meta_R" ||
#endif
                    name == "Command_L" || name == "Command_R") { command_key = down; return; }
            if (!down) return;
            // #key already handled this key press: do not type it twice
            if (key_consumed) { key_consumed = false; return; }
            const int code = nameCode(name);
            if (code == 0 || !duplicateKey(HASH, code)) { keyName(name); echo_used = true; }
        }
    }

private:
    // ------------------------------------------------------------------ utils
    enum { HASH = 1, INLET = 2 };

    // Pd Vanilla delivers one key press both to us (#key, #keyname) and to a [key] / [keyname] wired to the
    // third inlet. The copy that comes by the other route in the same logical instant is dropped.
    bool duplicateKey(int route, int code) {
        const double now = clock_getlogicaltime();
        if (echo_route && echo_route != route && echo_code == code && echo_time == now) {
            echo_route = 0;
            return true;
        }
        echo_route = route;
        echo_code = code;
        echo_time = now;
        echo_used = false;
        return false;
    }

    // the #key number of a key name (0 for names that are not used while typing)
    static int nameCode(const std::string& n) {
        if (n == "Return" || n == "Enter") return 10;
        if (n == "Escape") return 27;
        if (n == "BackSpace") return 8;
        if (n == "Left") return 1001;          // arrows: the same press from #keyname and the third inlet
        if (n == "Right") return 1002;
        if (n == "Home") return 1003;
        if (n == "End") return 1004;
        if (n == "Up") return 1005;
        if (n == "Down") return 1006;
        if (n == "period") return '.';
        if (n == "minus") return '-';
        if (n.size() == 1) return static_cast<unsigned char>(n[0]);
        if (n.size() == 4 && n.rfind("KP_", 0) == 0) return static_cast<unsigned char>(n[3]);
        return 0;
    }

    static std::string atomText(const t_atom& a) {
        if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
        char b[48];
        std::snprintf(b, sizeof(b), "%g", static_cast<double>(a.a_w.w_float));
        return b;
    }
    static std::string easingName(const std::string& n) { return (n == "line" || n.empty()) ? "linear" : n; }

    void applyTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_bg     = dark ? Color::fromHSB(0, 0, 0.35f) : Color::fromHSB(0, 0, 0.93f);
        c_text   = dark ? Color::fromHSB(0, 0, 0.90f) : Color(0x22, 0x22, 0x22);
        c_border = dark ? Color::fromHSB(0, 0, 0.60f) : Color::fromHSB(0, 0, 0.50f);
        c_active = Color::fromHSB(0.6f, 0.8f, 0.9f);
        c_highlight = dark ? Color::fromHSB(0, 0, 0.60f) : Color::fromHSB(0, 0, 0.73f);
    }

public:
    void onTheme(const gramsci::theme::Theme& t) {
        dark        = t.dark();
        c_bg        = t.surface;
        c_text      = t.text;
        c_border    = t.border;
        c_active    = t.accent;
        c_highlight = gramsci::Color::lerp(t.surface, t.textDim, 0.40f);
    }
private:

    void setValue(float v) {
        value = limit(v);
        if (typing) { buffer = display(); replace_on_type = true; edited = false; caret = static_cast<int>(buffer.size()); }
        repaint(gramsci::LAYER_MAIN);
    }

    static std::string fmtG(float v) {
        char b[48];
        std::snprintf(b, sizeof(b), "%.7g", static_cast<double>(v));
        return b;
    }

    // ----------------------------------------------------- per-digit precision
    // the power of ten of the digit at x; right of the text, finer places
    int powerAt(float x) const {
        std::string t = display();
        if (t.find('.') == std::string::npos) t += ".";
        const float fs = fitFont(t);
        float cur = 4.0f;
        int idx = 0;
        for (; idx < static_cast<int>(t.size()); ++idx) {
            const float a = charAdv(t[idx], fs);
            if (x < cur + a) break;
            cur += a;
        }
        while (idx >= static_cast<int>(t.size()) && x >= cur + charAdv('0', fs) && idx < static_cast<int>(t.size()) + 8) {
            cur += charAdv('0', fs);
            ++idx;
        }
        return powerOfIndex(t, idx);
    }

    // ----------------------------------------------------------------- typing
    void startTyping() {
        if (verbose) post("gr.numbox: typing mode on");
        if (typing_owner && typing_owner != this) {
            GrNumbox* prev = typing_owner;
            gramsci::StateLock lk(prev->stateMutex());
            if (prev->typing) prev->confirmTyping();
        }
        typing_owner = this;
        typing = true;
        beginTyping();
        requestNativeEditor();
        startKeyCapture();
    }

    // PlugData (macOS): capture the keyboard ourselves while typing (Vanilla has #key, and its GUI is
    // another process). With the capture on, PlugData never sees these keys, so a [key] wired to the
    // third inlet does not type twice.
    void startKeyCapture() {
        if (keymon_on || use_native_editor || !needsKeyCapture()) return;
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

    static void onKeyPoll(GrNumbox* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->keymon_on) return;
        int code;
        while (self->keymon_on && gr_keymon::pop(code)) {
            ++self->n_key;
            if (self->verbose) post("gr.numbox: native key %d", code);
            self->keyCode(code);
            if (self->debug) self->repaint(gramsci::LAYER_MAIN);
        }
        if (self->keymon_on) clock_delay(self->key_clock, 15.0);
    }

    // PlugData: ask for a native text field covering the object (no-op where unsupported)
    void requestNativeEditor() {
        if (!use_native_editor || gramsci::isPlugDataLuaHost() || !hdr.gfx.plugdata_draw_callback || native_editor) return;
        native_editor = true;
        const std::string t = buffer;
        t_atom a[6];
        SETSYMBOL(&a[0], gensym(t.c_str()));
        SETFLOAT(&a[1], 1.0f);
        SETFLOAT(&a[2], 1.0f);
        SETFLOAT(&a[3], static_cast<float>(width()) - 2.0f);
        SETFLOAT(&a[4], static_cast<float>(height()) - 2.0f);
        SETFLOAT(&a[5], fitFont(t.empty() ? "0" : t));
        hdr.gfx.plugdata_draw_callback(this, -1, gensym("lua_edit_text"), 6, a);
    }

    void closeNativeEditor() {
        if (!native_editor) return;
        native_editor = false;
        if (hdr.gfx.plugdata_draw_callback)
            hdr.gfx.plugdata_draw_callback(this, -1, gensym("lua_edit_close"), 0, nullptr);
    }

    void confirmTyping() {
        typing = false;
        stopKeyCapture();
        closeNativeEditor();
        if (typing_owner == this) typing_owner = nullptr;
        if (commit()) output();
        repaint(gramsci::LAYER_MAIN);
    }

    void cancelTyping() {
        typing = false;
        stopKeyCapture();
        closeNativeEditor();
        if (typing_owner == this) typing_owner = nullptr;
        repaint(gramsci::LAYER_MAIN);
    }

    bool commandHeld() const {
#ifdef __APPLE__
        const CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
        if (flags & (kCGEventFlagMaskCommand | kCGEventFlagMaskControl)) return true;
#endif
        return command_key;
    }

    void caretKey(const std::string& key) {
        moveCaret(key, commandHeld());
        repaint(gramsci::LAYER_MAIN);
    }

    void stepValue(int direction) {
        bool shift = shift_key, alt = alt_key;
#ifdef __APPLE__
        const CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
        shift = shift || (flags & kCGEventFlagMaskShift);
        alt = alt || (flags & kCGEventFlagMaskAlternate);
#endif
        step(direction, shift, alt);
        output();
        repaint(gramsci::LAYER_MAIN);
    }

    void typeKey(char c) {
        typeChar(c);
        repaint(gramsci::LAYER_MAIN);
    }
    void eraseKey() {
        backspace();
        repaint(gramsci::LAYER_MAIN);
    }

    bool keyCode(int code) {
        if (!typing) return false;
        if (code == 13 || code == 10) { confirmTyping(); return true; }
        if (code == 27) { cancelTyping(); return true; }
        if (code == 8 || code == 127) { eraseKey(); return true; }
        if (code == gr_keymon::Left) { caretKey("Left"); return true; }         // native key capture
        if (code == gr_keymon::Right) { caretKey("Right"); return true; }
        if (code == gr_keymon::Home) { caretKey("Home"); return true; }
        if (code == gr_keymon::End) { caretKey("End"); return true; }
        if (code == gr_keymon::Up) { stepValue(1); return true; }
        if (code == gr_keymon::Down) { stepValue(-1); return true; }
        if (code >= 32 && code <= 126) {
            char c = static_cast<char>(code);
            if (c != '\0' && std::strchr("0123456789.-eE", c)) { typeKey(c); return true; }
        }
        return false;
    }

    void keyName(const std::string& n) {
        if (!typing) return;
        if (n == "Return" || n == "Enter") confirmTyping();
        else if (n == "Escape") cancelTyping();
        else if (n == "BackSpace" || n == "Delete") eraseKey();
        else if (n == "Left" || n == "Right" || n == "Home" || n == "End") caretKey(n);
        else if (n == "Up" || n == "Down") stepValue(n == "Up" ? 1 : -1);
        else if (n.size() == 1 && std::strchr("0123456789", n[0])) typeKey(n[0]);
        else if (n == "period" || n == ".") typeKey('.');
        else if (n == "minus" || n == "-") typeKey('-');
        else if (n.size() == 4 && n.rfind("KP_", 0) == 0 && std::isdigit(static_cast<unsigned char>(n[3]))) typeKey(n[3]);
        else if (n == "e" || n == "E") typeKey(shift_key ? 'E' : 'e');
    }

    // ------------------------------------------------------------ line engine
    void stopLine() {
        if (line_running) { clock_unset(line_clock); line_running = false; }
    }

    void startLine(float target, float ms, const std::string& easing, float p1, float p2) {
        stopLine();
        target = limit(target);
        if (ms <= 0.0f) { setValue(target); output(); return; }
        line_start = value;
        line_target = target;
        line_total = static_cast<int>(std::clamp(std::ceil(ms / line_grain), 1.0f, 1e8f));
        line_tick = 0;
        line_easing = easing;
        line_p1 = p1;
        line_p2 = p2;
        line_running = true;
        clock_delay(line_clock, line_grain);
    }

    static void onLineTick(GrNumbox* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->line_running) return;
        self->line_tick++;
        float t = std::min(1.0f, static_cast<float>(self->line_tick) / static_cast<float>(self->line_total));
        float e = gramsci::Easing::evaluate(t, self->line_easing, self->line_p1, self->line_p2);
        self->setValue(self->line_start + (self->line_target - self->line_start) * e);
        self->output();
        if (self->line_tick >= self->line_total) self->line_running = false;
        else clock_delay(self->line_clock, self->line_grain);
    }

    // ----------------------------------------------------------------- output
    void output() {
        if (data_fps > 0.0f) {
            if (data_clock_running) { data_pending = true; return; }
            outletFloat(0, outValue());
            data_clock_running = true;
            clock_delay(data_clock, 1000.0 / static_cast<double>(data_fps));
        } else {
            outletFloat(0, outValue());
        }
    }

    static void onDataTick(GrNumbox* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->data_clock_running = false;
        if (self->data_pending) { self->data_pending = false; self->output(); }
    }
};

extern "C" void setup_gr0x2enumbox(void) {
    GrNumbox::registerClass("gr.numbox");
    GrNumbox::registerAlias("gr.f");
}
extern "C" void setup_gr0x2ef(void) {
    setup_gr0x2enumbox();
}
