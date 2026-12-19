/**
 * @file m.cpp
 * @brief gr.m - message box with theme support (gr.config), inline editing, and abstraction dollar-arg expansion (#$0, #$1, ...)
 *
 * Behaves like Pd's message box:
 *   - Single click in Run mode (or bang/float/symbol/list/anything) evaluates the stored message(s).
 *   - Double-click or Shift+click in Run mode (or `edit` message) opens inline text editing directly in the box.
 *   - Supports `;` (send to named Pd receiver) and `,` (multiple messages), plus `$1`, `$2`, ...
 *     from incoming lists/values.
 *   - `$a` is replaced by all the incoming arguments ("mess $a" with the list 1 2 3 sends "mess 1 2 3").
 *   - Supports `set`, `add`, `add2`, `addcomma`, `addsemi`, `adddollar`, `adddollsym`, `addarg`.
 *   - `addarg <n>` appends `#$<n>` (e.g. `addarg 0` -> `#$0`, `addarg 1` -> `#$1`).
 *   - Expands `#$0`, `#$1`, `#$2`, ... (standalone or embedded like `#$0-gain`) using the
 *     enclosing canvas/abstraction's `$0` and creation arguments instead of incoming list items.
 *   - Styled via the active gr.config theme (like gr.numbox).
 */

#include "gramsci.hpp"
#include "gr_keymon.h"
#include "gr_textedit.h"
#include "gr_dollar.h"

#include <map>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using gramsci::dollar::findNamedArg;
using gramsci::dollar::isIdentChar;

class GrMessage : public gramsci::Object<GrMessage> {
public:
    static constexpr bool editsArguments() { return true; }
    static constexpr bool usesArgumentLine() { return true; }
    static constexpr bool keepsByDefault() { return true; }

    struct Responder {
        t_pd pd;
        GrMessage* owner;
    };

    enum { KEY = 100, KEYNAME = 101, LUAKEYS = 102 };
    enum { HASH = 1, INLET = 2 };

    t_binbuf* msg_buf = nullptr;
    Responder responder{};
    t_clock* flash_clock = nullptr;
    t_clock* key_clock = nullptr;
    t_clock* init_clock = nullptr;
    bool pressed = false;
    bool marked = false;                  // the last gr.m sent in its patch window keeps a mark
    inline static std::map<const void*, GrMessage*> last_sent;
    bool dark = false;
    bool auto_width = true;
    bool edited_inline = false;
    bool synced_from_binbuf = false;
    float font_override = 0.0f;

    // Inline typing state (mirrors gr.numbox)
    bool typing = false;
    bool keymon_on = false;
    bool use_native_editor = false;
    bool native_editor = false;
    bool key_consumed = false;
    bool echo_used = false;
    int echo_route = 0;
    int echo_code = 0;
    double echo_time = -1.0;
    double last_press_t = -1e9;
    bool sel_dragging = false;
    std::string edit_text;
    size_t caret = 0;
    size_t sel_anchor = 0;
    inline static GrMessage* typing_owner = nullptr;

    gramsci::Color c_bg, c_text, c_border, c_active;

    static t_class* responderClass() {
        static t_class* cls = nullptr;
        if (!cls) {
            cls = class_new(gensym("_gr_m_responder"), nullptr, nullptr, sizeof(Responder), CLASS_PD, A_NULL);
            class_addbang(cls, reinterpret_cast<t_method>(&GrMessage::respBang));
            class_addfloat(cls, reinterpret_cast<t_method>(&GrMessage::respFloat));
            class_addsymbol(cls, reinterpret_cast<t_method>(&GrMessage::respSymbol));
            class_addlist(cls, reinterpret_cast<t_method>(&GrMessage::respList));
            class_addanything(cls, reinterpret_cast<t_method>(&GrMessage::respAnything));
        }
        return cls;
    }

    static void respBang(Responder* r) { r->owner->outletBang(0); }
    static void respFloat(Responder* r, t_floatarg f) { r->owner->outletFloat(0, f); }
    static void respSymbol(Responder* r, t_symbol* s) { r->owner->outletSymbol(0, s); }
    static void respList(Responder* r, t_symbol*, int argc, t_atom* argv) { r->owner->outletList(0, argc, argv); }
    static void respAnything(Responder* r, t_symbol* s, int argc, t_atom* argv) { r->owner->outletAnything(0, s, argc, argv); }

    ~GrMessage() {
        stopRenderWorker();
        if (typing_owner == this) typing_owner = nullptr;
        for (auto it = last_sent.begin(); it != last_sent.end();) it = it->second == this ? last_sent.erase(it) : std::next(it);
        if (keymon_on) gr_keymon::stop();
        if (key_clock) clock_free(key_clock);
        if (init_clock) clock_free(init_clock);
        if (flash_clock) clock_free(flash_clock);
        if (msg_buf) binbuf_free(msg_buf);
    }

    static void onFlashOff(GrMessage* x) {
        x->pressed = false;
        x->repaint(gramsci::LAYER_MAIN);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark     = t.dark();
        c_bg     = t.surface;
        c_text   = t.text;
        c_border = t.border;
        c_active = t.accent;
    }

    void setup(const gramsci::ArgParser& p) {
        msg_buf = binbuf_new();
        responder.pd = responderClass();
        responder.owner = this;
        flash_clock = clock_new(this, reinterpret_cast<t_method>(&GrMessage::onFlashOff));
        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrMessage::onKeyPoll));
        init_clock = clock_new(this, reinterpret_cast<t_method>(&GrMessage::onInitTick));

        font_override = p.getFloat("fontsize size", 0.0f);
        use_native_editor = p.getBool("nativeeditor", false);
        auto_width = !p.has("width w");
        float w = p.getFloat("width w", 60.0f);
        float h = p.getFloat("height h", 20.0f);

        useTheme(p);
        c_bg     = colorArg(p, "bgcolor bg", c_bg);
        c_text   = colorArg(p, "color textcolor fg", c_text);
        c_border = colorArg(p, "bordercolor border", c_border);
        c_active = colorArg(p, "activecolor accent", c_active);

        for (const auto& v : p.positional()) {
            t_atom a;
            if (!v.is_symbol) {
                SETFLOAT(&a, v.f);
            } else {
                appendSymbolToken(a, v.raw);
            }
            binbuf_add(msg_buf, 1, &a);
        }

        createInlets(1);
        createOutlets(1);
        bindExtra("#key", KEY);
        bindExtra("#keyname", KEYNAME);
        bindExtra("luakeys", LUAKEYS);

        setResizable(true, 36, 18, false);
        if (auto_width) w = desiredWidth(h);
        setSize(w, h);
        clock_delay(init_clock, 0);
    }

    static void onInitTick(GrMessage* self) {
        self->syncFromObjectBinbuf();
    }

    void syncFromObjectBinbuf() {
        if (synced_from_binbuf || edited_inline) return;
        t_binbuf* b = hdr.pd.te_binbuf;
        if (!b) return;
        synced_from_binbuf = true;
        int n = binbuf_getnatom(b);
        if (n <= 1) return;
        t_atom* vec = binbuf_getvec(b);
        binbuf_clear(msg_buf);
        for (int i = 1; i < n; ++i) {
            if (vec[i].a_type == A_SYMBOL && vec[i].a_w.w_symbol &&
                vec[i].a_w.w_symbol->s_name && vec[i].a_w.w_symbol->s_name[0] == '@') {
                break;
            }
            binbuf_add(msg_buf, 1, &vec[i]);
        }
        refreshLayout();
    }

    static void appendSymbolToken(t_atom& a, const std::string& raw) {
        if (raw == ";") {
            SETSEMI(&a);
        } else if (raw == ",") {
            SETCOMMA(&a);
        } else if (raw.size() >= 2 && raw[0] == '$') {
            bool all_digits = true;
            for (size_t i = 1; i < raw.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(raw[i]))) { all_digits = false; break; }
            }
            if (all_digits) {
                int n = std::atoi(raw.c_str() + 1);
                SETDOLLAR(&a, n < 0 ? 0 : n);
            } else {
                SETDOLLSYM(&a, gensym(raw.c_str()));
            }
        } else {
            SETSYMBOL(&a, gensym(raw.c_str()));
        }
    }

    std::string displayText() const {
        if (!msg_buf) return "";
        char* buf = nullptr;
        int len = 0;
        binbuf_gettext(msg_buf, &buf, &len);
        std::string s = (buf && len > 0) ? std::string(buf, static_cast<size_t>(len)) : std::string();
        if (buf) freebytes(buf, static_cast<size_t>(len));
        while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
        for (char& c : s) {
            if (c == '\n') c = ' ';
        }
        return s;
    }

    float fontSize(float H) const {
        float fs = font_override > 0.0f ? font_override : std::min(H * 0.62f, 14.0f);
        return std::max(8.0f, fs);
    }

    float desiredWidth(float H, const std::string& override_text = std::string(), bool use_override = false) {
        std::string t = use_override ? override_text : displayText();
        float fs = fontSize(H);
        float tw = textWidth(t.empty() ? " " : t, fs);
        return std::max(36.0f, tw + 16.0f);
    }

    void refreshLayout() {
        if (auto_width) {
            float H = static_cast<float>(height());
            setSize(typing ? desiredWidth(H, edit_text, true) : desiredWidth(H), H);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    // ---------------------------------------------------------------- drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width());
        const float H = static_cast<float>(height());

        const bool lit = pressed || typing;
        g.setColor(lit ? c_active : marked ? gramsci::Color::lerp(c_border, c_active, 0.65f) : c_border);
        g.fillRoundedRect(0, 0, W, H, 2.0f);

        const float edge = pressed ? 2.0f : 1.0f;         // sending flashes as a bang does
        g.setColor(pressed ? gramsci::Color::lerp(c_bg, c_active, 0.42f)
                   : marked ? gramsci::Color::lerp(c_bg, c_active, 0.11f) : c_bg);
        g.fillRoundedRect(edge, edge, W - 2.0f * edge, H - 2.0f * edge, 2.0f);

        // Subtle right-side message-box accent notch
        g.setColor(lit || marked ? c_active : gramsci::Color::lerp(c_border, c_bg, 0.35f));
        g.fillRect(W - 3.0f, 4.0f, 2.0f, std::max(2.0f, H - 8.0f));

        const std::string t = typing ? edit_text : displayText();
        const float fs = fontSize(H);
        if (typing && caret != sel_anchor) {
            const size_t s0 = std::min(caret, sel_anchor), s1 = std::max(caret, sel_anchor);
            const float sx = 6.0f + textWidth(t.substr(0, s0), fs);
            const float sw = textWidth(t.substr(s0, s1 - s0), fs);
            const float top = std::max(3.0f, H * 0.5f - fs * 0.55f);
            g.setColor(c_active.withAlpha(0.32f));
            g.fillRoundedRect(sx - 1.0f, top, std::min(sw + 2.0f, std::max(2.0f, W - sx - 4.0f)), std::min(fs * 1.1f, H - 6.0f), 2.0f);
        }
        if (!t.empty()) {
            g.setColor(c_text);
            drawTextCY(g, t, 6.0f, H * 0.5f, std::max(4.0f, W - 12.0f), fs);
        }
        if (typing) {
            size_t cpos = std::min(caret, t.size());
            float cx = 6.0f + textWidth(t.substr(0, cpos), fs);
            if (cx > W - 5.0f) cx = W - 5.0f;
            float top = std::max(3.0f, H * 0.5f - fs * 0.55f);
            g.setColor(c_active);
            g.fillRect(cx, top, 1.5f, std::min(fs * 1.1f, H - 6.0f));
        }
    }

    // ---------------------------------------------------------------- inline typing
    static bool needsKeyCapture() {
#ifdef __APPLE__
        return true;
#else
        return false;
#endif
    }

    void requestNativeEditor() {
        if (!use_native_editor || gramsci::isPlugDataLuaHost() || !hdr.gfx.plugdata_draw_callback || native_editor) return;
        native_editor = true;
        t_atom a[6];
        SETSYMBOL(&a[0], gensym(edit_text.c_str()));
        SETFLOAT(&a[1], 1.0f);
        SETFLOAT(&a[2], 1.0f);
        SETFLOAT(&a[3], static_cast<float>(width()) - 2.0f);
        SETFLOAT(&a[4], static_cast<float>(height()) - 2.0f);
        SETFLOAT(&a[5], fontSize(static_cast<float>(height())));
        hdr.gfx.plugdata_draw_callback(this, -1, gensym("lua_edit_text"), 6, a);
    }

    void closeNativeEditor() {
        if (!native_editor) return;
        native_editor = false;
        if (hdr.gfx.plugdata_draw_callback)
            hdr.gfx.plugdata_draw_callback(this, -1, gensym("lua_edit_close"), 0, nullptr);
    }

    void startTyping() {
        if (typing_owner && typing_owner != this) {
            GrMessage* prev = typing_owner;
            gramsci::StateLock lk(prev->stateMutex());
            if (prev->typing) prev->confirmTyping();
        }
        typing_owner = this;
        typing = true;
        edit_text = displayText();
        caret = edit_text.size();
        sel_anchor = caret;
        sel_dragging = false;
        requestNativeEditor();
        if (!keymon_on && !use_native_editor && needsKeyCapture()) {
            if (gr_keymon::start(true)) {
                keymon_on = true;
                clock_delay(key_clock, 15.0);
            }
        }
        refreshLayout();
    }

    void stopKeyCapture() {
        if (!keymon_on) return;
        keymon_on = false;
        gr_keymon::stop();
        clock_unset(key_clock);
    }

    void confirmTyping() {
        typing = false;
        stopKeyCapture();
        closeNativeEditor();
        if (typing_owner == this) typing_owner = nullptr;
        binbuf_clear(msg_buf);
        if (!edit_text.empty()) {
            binbuf_text(msg_buf, edit_text.data(), edit_text.size());
        }
        edited_inline = true;
        if (canvas()) canvas_dirty(canvas(), 1);
        refreshLayout();
    }

    void cancelTyping() {
        typing = false;
        stopKeyCapture();
        closeNativeEditor();
        if (typing_owner == this) typing_owner = nullptr;
        refreshLayout();
    }

    gramsci::TextEdit makeEdit() const { return gramsci::TextEdit{edit_text, caret, sel_anchor}; }
    void applyEdit(const gramsci::TextEdit& ed, bool relayout = true) {
        edit_text = ed.text;
        caret = ed.caret;
        sel_anchor = ed.anchor;
        if (relayout) refreshLayout();
        else repaint(gramsci::LAYER_MAIN);
    }

    void insertChar(char c) {
        auto ed = makeEdit();
        ed.replaceSelection(std::string(1, c));
        applyEdit(ed);
    }

    void doBackspace() {
        auto ed = makeEdit();
        ed.handleKey(8);
        applyEdit(ed);
    }

    void doForwardDelete() {
        auto ed = makeEdit();
        ed.handleKey(gr_keymon::ForwardDelete);
        applyEdit(ed);
    }

    static void onKeyPoll(GrMessage* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->keymon_on || !self->typing) return;
        int code = 0;
        while (self->keymon_on && self->typing && gr_keymon::pop(code)) {
            if (code == gr_keymon::Click) { self->confirmTyping(); return; }
            if (code == 13 || code == 10 || code == gr_keymon::Enter) { self->confirmTyping(); return; }
            if (code == 27) { self->cancelTyping(); return; }
            auto ed = self->makeEdit();
            if (ed.handleKey(code, false)) self->applyEdit(ed);
        }
        if (self->keymon_on && self->typing) clock_delay(self->key_clock, 15.0);
    }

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

    bool keyCode(int code) {
        if (!typing) return false;
        if (code == 13 || code == 10) { confirmTyping(); return true; }
        if (code == 27) { cancelTyping(); return true; }
        if (code == 8 || code == 127) { doBackspace(); return true; }
        if (code >= 32 && code <= 126) {
            insertChar(static_cast<char>(code));
            return true;
        }
        return false;
    }

    void keyName(const std::string& n) {
        if (!typing) return;
        if (n == "Return" || n == "Enter") confirmTyping();
        else if (n == "Escape") cancelTyping();
        else if (n == "BackSpace") doBackspace();
        else if (n == "Delete") doForwardDelete();
        else if (n == "Left") { if (caret > 0) --caret; repaint(gramsci::LAYER_MAIN); }
        else if (n == "Right") { if (caret < edit_text.size()) ++caret; repaint(gramsci::LAYER_MAIN); }
        else if (n == "Home") { caret = 0; repaint(gramsci::LAYER_MAIN); }
        else if (n == "End") { caret = edit_text.size(); repaint(gramsci::LAYER_MAIN); }
        else if (n == "space") insertChar(' ');
        else if (n == "semicolon") insertChar(';');
        else if (n == "comma") insertChar(',');
        else if (n == "dollar") insertChar('$');
        else if (n == "numbersign") insertChar('#');
        else if (n.size() == 1 && static_cast<unsigned char>(n[0]) >= 32 && static_cast<unsigned char>(n[0]) <= 126) {
            insertChar(n[0]);
        }
    }

    void onInlet(int idx, t_symbol*, int argc, t_atom* argv) {
        if (idx == KEY) {
            if (!typing || keymon_on || argc < 1 || argv[0].a_type != A_FLOAT) return;
            const int code = static_cast<int>(atom_getfloat(&argv[0]));
            if (duplicateKey(HASH, code)) key_consumed = echo_used;
            else key_consumed = echo_used = keyCode(code);
        } else if (idx == KEYNAME || idx == LUAKEYS) {
            if (!typing || keymon_on || argc < 2 || argv[0].a_type != A_FLOAT) return;
            const bool down = atom_getfloat(&argv[0]) != 0.0f;
            if (!down) return;
            if (key_consumed) { key_consumed = false; return; }
            std::string name;
            if (argv[1].a_type == A_SYMBOL && argv[1].a_w.w_symbol) name = argv[1].a_w.w_symbol->s_name;
            keyName(name);
            echo_used = true;
        }
    }

    // ---------------------------------------------------------------- evaluation
    static bool isStandaloneHashDollar(const char* s, int& out_idx) {
        if (!s || s[0] != '#' || s[1] != '$' || !std::isdigit(static_cast<unsigned char>(s[2])))
            return false;
        for (const char* p = s + 2; *p; ++p) {
            if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
        }
        out_idx = std::atoi(s + 2);
        return true;
    }

    static bool isStandaloneHashAt(const char* s, std::string& out_key) {
        if (!s || s[0] != '#' || s[1] != '@' || !isIdentChar(s[2])) return false;
        for (const char* p = s + 2; *p; ++p) {
            if (!isIdentChar(*p)) return false;
        }
        out_key = s + 2;
        return true;
    }

    static std::string atomToStr(const t_atom& a) {
        if (a.a_type == A_FLOAT) {
            char nb[48];
            std::snprintf(nb, sizeof(nb), "%g", static_cast<double>(atom_getfloat(const_cast<t_atom*>(&a))));
            return nb;
        }
        if ((a.a_type == A_SYMBOL || a.a_type == A_DOLLSYM) && a.a_w.w_symbol && a.a_w.w_symbol->s_name)
            return a.a_w.w_symbol->s_name;
        return "";
    }

    void evaluate(int argc, t_atom* argv) {
        syncFromObjectBinbuf();
        if (!msg_buf) return;
        int n = binbuf_getnatom(msg_buf);
        if (n <= 0) return;
        triggerFlash();                   // whatever sent it: a click or the inlet
        markSent();

        t_canvas* cnv = canvas();
        int dzero = 0;
        int cargc = 0;
        t_atom* cargv = nullptr;
        if (cnv) {
            canvas_setcurrent(cnv);
            t_symbol* dz = canvas_realizedollar(cnv, gensym("$0"));
            if (dz && dz->s_name) dzero = std::atoi(dz->s_name);
            canvas_getargs(&cargc, &cargv);
            canvas_unsetcurrent(cnv);
        }

        t_binbuf* expanded = binbuf_new();
        t_atom* vec = binbuf_getvec(msg_buf);
        std::vector<t_atom> named_vals;
        for (int i = 0; i < n; ++i) {
            t_atom a = vec[i];
            if (gramsci::dollar::isAll(a)) {            // $a: every incoming argument
                if (argc) binbuf_add(expanded, argc, argv);
                continue;
            }
            if ((a.a_type == A_SYMBOL || a.a_type == A_DOLLSYM) && a.a_w.w_symbol && a.a_w.w_symbol->s_name) {
                const char* s = a.a_w.w_symbol->s_name;
                std::string key;
                int idx = 0;
                if (isStandaloneHashAt(s, key)) {
                    if (findNamedArg(cargc, cargv, key.c_str(), named_vals)) {
                        binbuf_add(expanded, static_cast<int>(named_vals.size()), named_vals.data());
                        continue;
                    }
                    SETFLOAT(&a, 0);
                } else if (isStandaloneHashDollar(s, idx)) {
                    if (idx == 0) {
                        SETFLOAT(&a, static_cast<t_float>(dzero));
                    } else if (idx >= 1 && idx <= cargc && cargv) {
                        a = cargv[idx - 1];
                    } else {
                        SETFLOAT(&a, 0);
                    }
                } else if (std::strstr(s, "#@") != nullptr || std::strstr(s, "#$") != nullptr) {
                    std::string tmp;
                    tmp.reserve(std::strlen(s));
                    for (size_t j = 0; s[j];) {
                        if (s[j] == '#' && s[j + 1] == '@' && isIdentChar(s[j + 2])) {
                            size_t k = j + 2;
                            while (s[k] && isIdentChar(s[k])) ++k;
                            std::string kname(s + j + 2, k - (j + 2));
                            if (findNamedArg(cargc, cargv, kname.c_str(), named_vals)) {
                                tmp += atomToStr(named_vals[0]);
                            } else {
                                tmp.push_back('0');
                            }
                            j = k;
                        } else if (s[j] == '#' && s[j + 1] == '$') {
                            ++j;  // drop '#' so canvas_realizedollar expands '$N'
                        } else {
                            tmp.push_back(s[j++]);
                        }
                    }
                    if (cnv && tmp.find('$') != std::string::npos) {
                        t_symbol* realized = canvas_realizedollar(cnv, gensym(tmp.c_str()));
                        SETSYMBOL(&a, realized);
                    } else {
                        SETSYMBOL(&a, gensym(tmp.c_str()));
                    }
                }
            }
            binbuf_add(expanded, 1, &a);
        }

        binbuf_eval(expanded, &responder.pd, argc, argv);
        binbuf_free(expanded);
    }

    void triggerFlash() {
        if (!pressed) {                   // a fast stream keeps it lit without redrawing
            pressed = true;
            repaint(gramsci::LAYER_MAIN);
        }
        if (flash_clock) clock_delay(flash_clock, 180.0);
    }
    void markSent() {
        GrMessage*& last = last_sent[canvas()];
        if (last && last != this) {
            gramsci::StateLock lk(last->stateMutex());
            last->marked = false;
            last->repaint(gramsci::LAYER_MAIN);
        }
        last = this;
        if (!marked) {
            marked = true;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // ---------------------------------------------------------------- mouse
    void mousePressed(float x, float, int, int mods) {
        if (typing) {
            const float fs = fontSize(static_cast<float>(height()));
            auto ed = makeEdit();
            caret = ed.indexFromX(x - 6.0f, [&](const std::string& s) { return textWidth(s, fs); });
            if (!(mods & 1)) sel_anchor = caret;
            sel_dragging = true;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        const double now = clock_getlogicaltime();
        const bool dbl = clock_gettimesince(last_press_t) < 400.0;
        last_press_t = now;
        const bool shift = (mods & 1) != 0;
        if (dbl || shift || (canvas() && canvas()->gl_edit)) {
            startTyping();
            return;
        }
        evaluate(0, nullptr);
    }

    void mouseDragged(float x, float, float, float, int) {
        if (!typing || !sel_dragging) return;
        const float fs = fontSize(static_cast<float>(height()));
        auto ed = makeEdit();
        caret = ed.indexFromX(x - 6.0f, [&](const std::string& s) { return textWidth(s, fs); });
        repaint(gramsci::LAYER_MAIN);
    }

    void mouseReleased(float, float, int) { sel_dragging = false; }

    // ---------------------------------------------------------------- messages
    void onBang(int) {
        evaluate(0, nullptr);
    }

    void onFloat(int, float f) {
        t_atom a;
        SETFLOAT(&a, f);
        evaluate(1, &a);
    }

    void onSymbol(int, t_symbol* s) {
        t_atom a;
        SETSYMBOL(&a, s);
        evaluate(1, &a);
    }

    void onList(int, int argc, t_atom* argv) {
        evaluate(argc, argv);
    }

    void addAtomsNormalized(int argc, t_atom* argv) {
        for (int i = 0; i < argc; ++i) {
            t_atom a = argv[i];
            if ((a.a_type == A_SYMBOL || a.a_type == A_DOLLSYM) && a.a_w.w_symbol && a.a_w.w_symbol->s_name) {
                if (std::strcmp(a.a_w.w_symbol->s_name, ";") == 0) SETSEMI(&a);
                else if (std::strcmp(a.a_w.w_symbol->s_name, ",") == 0) SETCOMMA(&a);
            }
            binbuf_add(msg_buf, 1, &a);
        }
    }

    static std::string encodeStateText(const std::string& in) {
        std::string out;
        out.reserve(in.size() * 2);
        for (char c : in) {
            if (c == '$') out += "__GRD__";
            else if (c == ';') out += "__GRS__";
            else if (c == ',') out += "__GRC__";
            else out.push_back(c);
        }
        return out;
    }

    static std::string decodeStateText(const std::string& in) {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size();) {
            if (in.compare(i, 7, "__GRD__") == 0) { out.push_back('$'); i += 7; }
            else if (in.compare(i, 7, "__GRS__") == 0) { out.push_back(';'); i += 7; }
            else if (in.compare(i, 7, "__GRC__") == 0) { out.push_back(','); i += 7; }
            else { out.push_back(in[i]); ++i; }
        }
        return out;
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (s == gensym("edit")) {
            startTyping();
            return;
        }
        if (s == gensym("textedited")) {
            native_editor = false;
            if (!typing) return;
            std::string text;
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol)
                text = argv[0].a_w.w_symbol->s_name;
            bool committed = (argc >= 2 && argv[1].a_type == A_FLOAT && atom_getfloat(&argv[1]) != 0.0f);
            if (committed) {
                edit_text = text;
                confirmTyping();
            } else {
                cancelTyping();
            }
            return;
        }
        if (s == gensym("settext")) {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) {
                const char* txt = argv[0].a_w.w_symbol->s_name;
                binbuf_clear(msg_buf);
                if (txt && *txt) binbuf_text(msg_buf, txt, std::strlen(txt));
                edited_inline = true;
                refreshLayout();
            }
            return;
        }
        if (s == gensym("setenc")) {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) {
                std::string txt = decodeStateText(argv[0].a_w.w_symbol->s_name);
                binbuf_clear(msg_buf);
                if (!txt.empty()) binbuf_text(msg_buf, txt.data(), txt.size());
                edited_inline = true;
                refreshLayout();
            }
            return;
        }
        if (s == gensym("set")) {
            binbuf_clear(msg_buf);
            addAtomsNormalized(argc, argv);
            edited_inline = true;
            refreshLayout();
            return;
        }
        if (s == gensym("add")) {
            addAtomsNormalized(argc, argv);
            binbuf_addsemi(msg_buf);
            edited_inline = true;
            refreshLayout();
            return;
        }
        if (s == gensym("add2")) {
            addAtomsNormalized(argc, argv);
            edited_inline = true;
            refreshLayout();
            return;
        }
        if (s == gensym("addcomma")) {
            t_atom a;
            SETCOMMA(&a);
            binbuf_add(msg_buf, 1, &a);
            edited_inline = true;
            refreshLayout();
            return;
        }
        if (s == gensym("addsemi")) {
            binbuf_addsemi(msg_buf);
            edited_inline = true;
            refreshLayout();
            return;
        }
        if (s == gensym("adddollar")) {
            t_atom a;
            int n = argc >= 1 ? static_cast<int>(atom_getfloat(argv)) : 0;
            SETDOLLAR(&a, n < 0 ? 0 : n);
            binbuf_add(msg_buf, 1, &a);
            edited_inline = true;
            refreshLayout();
            return;
        }
        if (s == gensym("adddollsym")) {
            t_atom a;
            t_symbol* sym = argc >= 1 ? atom_getsymbol(argv) : &s_;
            std::string full = std::string("$") + (sym && sym->s_name ? sym->s_name : "");
            SETDOLLSYM(&a, gensym(full.c_str()));
            binbuf_add(msg_buf, 1, &a);
            edited_inline = true;
            refreshLayout();
            return;
        }
        if (s == gensym("addarg")) {
            t_atom a;
            std::string full;
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol && argv[0].a_w.w_symbol->s_name) {
                const char* sym = argv[0].a_w.w_symbol->s_name;
                full = (sym[0] == '@' ? "#" : "#$") + std::string(sym);
            } else {
                int n = argc >= 1 ? static_cast<int>(atom_getfloat(argv)) : 0;
                if (n < 0) n = 0;
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%d", n);
                full = std::string("#$") + buf;
            }
            SETDOLLSYM(&a, gensym(full.c_str()));
            binbuf_add(msg_buf, 1, &a);
            edited_inline = true;
            refreshLayout();
            return;
        }
        if (s == gensym("fontsize")) {
            if (argc >= 1) font_override = atom_getfloat(argv);
            refreshLayout();
            return;
        }
        if (s == gensym("nativeeditor")) {
            use_native_editor = argc >= 1 && atom_getfloat(argv) != 0.0f;
            return;
        }

        // Any other selector is treated as a message list starting with `s` (like Pd's message box)
        std::vector<t_atom> list(static_cast<size_t>(argc) + 1);
        SETSYMBOL(&list[0], s);
        for (int i = 0; i < argc; ++i) list[static_cast<size_t>(i) + 1] = argv[i];
        evaluate(argc + 1, list.data());
    }

    // ---------------------------------------------------------------- state & properties
    void saveState(StateWriter& w) {
        if (edited_inline) {
            w.msg("setenc", Atoms().s(encodeStateText(displayText())));
        }
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addFloat("Font size (0 = auto)", "fontsize", font_override, 0.0f, 72.0f);
        b.addFloat("Width", "width", static_cast<float>(width()), 36.0f, 2000.0f);
        b.addFloat("Height", "height", static_cast<float>(height()), 18.0f, 400.0f);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Text", "color", c_text.toHex().c_str());
        b.addColor("Border", "bordercolor", c_border.toHex().c_str());
        b.addColor("Active border", "activecolor", c_active.toHex().c_str());

        b.section("Keyboard");
        b.addBool("plugdata native text field", "nativeeditor", use_native_editor);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        onAnything(0, gensym(method), argc, argv);
    }
};

extern "C" void setup_gr0x2emessage(void) {
    gramsci::Object<GrMessage>::registerClass("gr.message");
    gramsci::Object<GrMessage>::registerAlias("gr.m");
}
extern "C" void setup_gr0x2em(void) {
    setup_gr0x2emessage();
}
