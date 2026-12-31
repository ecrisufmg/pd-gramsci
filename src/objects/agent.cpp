/**
 * @file agent.cpp
 * @brief [gr.agent] - Describe a patch to an AI and have it created in the patch you are editing
 *
 * The object has a header with the switch "Inline | Window", the status and the question "open it?".
 * In the inline view (default, `@view inline`) requests and `/commands` are typed straight in the
 * patch; in the window view (`@view window`) the box is compact and the conversation happens in the
 * window. The inline field:
 *      Pd Vanilla               a Tk entry laid over the field while typing (as [messbox] does)
 *      PlugData, macOS/Windows  the object reads the keyboard itself while typing (core/gr_keymon.h)
 *      PlugData, Linux          #key / #keyname of PlugData 0.9.4 or later (no accents or shifted symbols)
 *      @nativeeditor 1          PlugData's own text field, in builds that offer it to externals
 * The full conversation also happens in a separate window run by a helper process, which talks to the
 * AI and writes the files (src/agent/):
 *      @mode native   gr_agent_host (.exe, .l_amd64), native window (default; macOS, Windows and Linux with WebKitGTK)
 *      @mode python   gr_agent/gr_agent_host.py, window in the web browser (needs Python 3.9 or newer)
 * This external only starts the helper and changes the patch: it creates, replaces, inspects,
 * opens and removes the subpatches and abstractions the helper asks for.
 *
 * Creation: [gr.agent] and the attributes @mode, @backend, @model, @target, @lang, @python, @view,
 *      @nativeeditor (@inline 1|0 is the same as @view inline|window).
 * Messages: chat (also bang), prompt <text or /command>, explain [pd <name>|selection|off] [level]
 *      (also teachme), fix [number|all], new, undo, apply, stop, open, later,
 *      view inline|window, edit [text], text <text>, submit, cancel,
 *      backend <name>, model <name>, target auto|subpatch|abstraction, lang <language>,
 *      mode native|python, python <path>
 * Outlet: status <idle|busy|ready|error> <text>, reply <text>, created <kind> <name>,
 *      opened <name>, removed <name>
 *
 * Based on pd-mcp-server by Jean-Francois Boisvenue (MIT): see src/agent/NOTICE.md.
 */

#include "gramsci.hpp"
#include "g_canvas.h"
#include "m_imp.h"
#include "../agent/agent_process.h"
#include "../agent/agent_protocol.h"
#include "../core/gr_balloon.h"
#include "../core/gr_connections.h"
#include "../core/gr_keymon.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>


class PxAgent : public gramsci::Object<PxAgent> {
public:
    // settings of this object: empty = whatever the helper's configuration says
    std::string mode_ = "native", backend_, model_, target_, libs_, workbench_, lang_, python_;
    bool inline_mode_ = true;
    // what the helper reports
    std::string shown_backend_, shown_model_, shown_place_;
    std::string state_ = "idle", status_;   // empty status: a hint that depends on the view
    std::string offer_kind_, offer_name_;
    // a patch that waits for the user's permission: "ask" (not created) or "disarm" (boxes blocked)
    std::string held_mode_;
    int held_count_ = 0;

    // inline prompt field
    std::string inline_text_, saved_draft_;
    size_t cursor_ = 0;                 // byte offset in inline_text_ (always on a UTF-8 boundary)
    bool editing_ = false, select_all_ = false;
    bool ctrl_down_ = false;
    double key_consumed_time_ = -1.0;
    int key_consumed_code_ = 0;
    int echo_route_ = 0, echo_code_ = 0;
    double echo_time_ = 0.0;
    bool echo_used_ = false;
    bool keymon_on_ = false;
    t_clock* key_clock_ = nullptr;
    t_clock* blur_clock_ = nullptr;     // ends the typing after a click outside the object
    double press_time_ = -1.0, click_time_ = -1.0;   // real time, seconds
    bool tk_entry_active_ = false;
    bool native_opt_ = false;           // @nativeeditor
    bool native_editor_ = false;        // PlugData's text field was requested
    std::vector<std::string> history_;
    int history_pos_ = -1;              // -1 = current draft, 0..N-1 = index in history_
    inline static PxAgent* editing_owner_ = nullptr;

    // without a theme: the grays and the blue of the other controls (as gr.tab)
    gramsci::Color c_bg{0xF2, 0xF2, 0xF2}, c_well{0xE6, 0xE6, 0xE6}, c_raised{0xFA, 0xFA, 0xFA},
        c_border{0xBF, 0xBF, 0xBF}, c_grid{0xD6, 0xD6, 0xD6}, c_fg{0x22, 0x22, 0x22}, c_dim{0x5E, 0x5E, 0x66},
        c_accent{0x2E, 0x69, 0x99}, c_on_accent{0xFF, 0xFF, 0xFF}, c_play{0x28, 0xA5, 0x5A},
        c_pause{0xD7, 0x9B, 0x1E}, c_rec{0xD2, 0x32, 0x3C};
    gramsci::Color c_brand = gramsci::theme::brandRed(false);     // "gr." in the name

    gragent::HostProcess host_;
    std::string in_, out_;
    t_clock* clock_ = nullptr;

    // layout & popup state
    float base_w_ = 270.0f, base_h_ = kInlineH;
    int expected_w_ = -1, expected_h_ = -1;
    bool grow_mode_ = false;
    bool visible_ = false;

    // busy spinner
    t_clock* spin_clock_ = nullptr;
    double spin_start_ = 0.0;
    float spin_angle_ = 0.0f;
    bool spinning_ = false;

    // backend & model selectors
    enum class PopupKind { None, Agent, Model };
    enum class PopupAction { Select, Refresh, TypeCustom };
    struct PopupItem {
        std::string label, value;
        PopupAction action = PopupAction::Select;
        bool separator = false, enabled = true, checked = false;
    };
    struct PopupRow { int idx; float y; float h; };
    struct PopupLayout {
        float px = 0, py = 0, pw = 0, ph = 0;
        bool arrows = false;
        float upY = 0, downY = 0, arrowH = 0;
        std::vector<PopupRow> rows;
    };
    enum class PopHitKind { None, Item, Up, Down, Popup };
    struct PopHit { PopHitKind kind = PopHitKind::None; int idx = -1; };

    std::vector<std::string> backends_;
    std::map<std::string, std::vector<std::string>> models_cache_;
    std::set<std::string> models_failed_;
    bool models_loading_ = false, pending_models_fetch_ = false;
    PopupKind popup_ = PopupKind::None;
    std::vector<PopupItem> popup_items_;
    int popup_hover_ = -1, popup_scroll_ = 0, popup_scroll_dir_ = 0;
    bool popup_press_opened_ = false;
    t_clock* popup_timeout_clock_ = nullptr;
    t_clock* popup_scroll_clock_ = nullptr;

    // compact reply log
    struct LogEntry { std::string role, text; };
    struct WrappedLine { std::string role, text; };
    std::vector<LogEntry> log_;
    int log_scroll_ = 0;
    bool log_at_bottom_ = true, log_dragging_ = false;
    float log_drag_y0_ = 0.0f;
    int log_drag_scroll0_ = 0;

    // connections of a replaced box that the new one could not take (yet)
    struct ParentLink {
        t_object* other;
        int outlet, inlet;
        bool from_box;   // true: box -> other
    };
    std::map<std::string, std::vector<ParentLink>> waiting_;

    ~PxAgent() {
        closeTkEntry();     // no repaint here: the object is being freed
        stopKeyCapture();
        if (editing_owner_ == this) editing_owner_ = nullptr;
        if (spin_clock_) { clock_unset(spin_clock_); clock_free(spin_clock_); spin_clock_ = nullptr; }
        if (popup_timeout_clock_) { clock_unset(popup_timeout_clock_); clock_free(popup_timeout_clock_); popup_timeout_clock_ = nullptr; }
        if (popup_scroll_clock_) { clock_unset(popup_scroll_clock_); clock_free(popup_scroll_clock_); popup_scroll_clock_ = nullptr; }
        stopHost();
        if (key_clock_) clock_free(key_clock_);
        if (blur_clock_) clock_free(blur_clock_);
        if (clock_) clock_free(clock_);
    }

    // ------------------------------------------------------------------ creation

    void onTheme(const gramsci::theme::Theme& t) {
        c_bg = t.surface;
        c_well = t.well;
        c_raised = t.raised;
        c_border = t.border;
        c_grid = t.grid;
        c_fg = t.text;
        c_dim = t.textDim;
        c_accent = t.accent;
        c_on_accent = t.onAccent;
        c_play = t.play;
        c_pause = t.pause;
        c_rec = t.rec;
        c_brand = gramsci::theme::brandRed(t.dark());       // the red of "gr."
        theme_colors_.clear();
        for (const gramsci::Color& c : {t.surface, t.well, t.raised, t.border, t.text, t.textDim, t.accent, t.onAccent}) {
            char hex[8];
            c.toHex(hex);
            theme_colors_.emplace_back(hex);
        }
        sendTheme();
        updateTkEntryColors();
    }

    // the window uses the colors of the object's theme
    std::vector<std::string> theme_colors_;
    void sendTheme() {
        if (theme_colors_.empty()) return;
        std::vector<std::string> line{"theme"};
        line.insert(line.end(), theme_colors_.begin(), theme_colors_.end());
        send(line);
    }

    static constexpr float kCompactH = 74.0f;
    static constexpr float kInlineH = 168.0f;

    void setup(const gramsci::ArgParser& parser) {
        clock_ = clock_new(this, reinterpret_cast<t_method>(&PxAgent::onTick));
        key_clock_ = clock_new(this, reinterpret_cast<t_method>(&PxAgent::onKeyPoll));
        blur_clock_ = clock_new(this, reinterpret_cast<t_method>(&PxAgent::onBlurTick));
        spin_clock_ = clock_new(this, reinterpret_cast<t_method>(&PxAgent::onSpinTick));
        popup_timeout_clock_ = clock_new(this, reinterpret_cast<t_method>(&PxAgent::onPopupTimeout));
        popup_scroll_clock_ = clock_new(this, reinterpret_cast<t_method>(&PxAgent::onPopupScrollTick));
        grow_mode_ = !overlaySupported();
        backends_.clear();
        for (int i = 1; i < kBackends; ++i) backends_.emplace_back(backendName(i));

        mode_ = parser.getString("mode", "native") == "python" ? "python" : "native";
        backend_ = parser.getText("backend agent", "");
        model_ = parser.getText("model", "");
        target_ = parser.getText("target", "");
        libs_ = libsValue(parser.getText("libs", ""));
        workbench_ = switchValue(parser.getText("workbench", ""));
        lang_ = parser.getText("lang", "");
        python_ = parser.getText("python", "");
        const std::string view = parser.getString("view", "");
        inline_mode_ = view.empty() ? parser.getBool("inline", true) : view != "window";
        native_opt_ = parser.getBool("nativeeditor", false);
        setResizable(true, 200, 54, false);
        const float defH = inline_mode_ ? kInlineH : kCompactH;
        base_w_ = std::max(200.0f, parser.getFloat("width w", 270.0f));
        base_h_ = std::max(54.0f, parser.getFloat("height h", defH));
        sizeTo(base_w_, base_h_);
        useTheme(parser);
        createInlets(1);
        createOutlets(1);
        bindExtra("gr-agent-fix", kFixButton);   // the buttons of the balloons
        bindExtra("#key", kKey);
        bindExtra("#keyname", kKeyName);
        bindExtra("luakeys", kLuaKeys);
    }

    static constexpr int kFixButton = 100, kKey = 101, kKeyName = 102, kLuaKeys = 103;

    void onInlet(int id, t_symbol* s, int argc, t_atom* argv) {
        if (id == kFixButton) {
            if (!s || std::string(s->s_name) != "gr-fix" || argc < 1) return;
            const std::string token = atom_getsymbol(argv)->s_name;
            // every [gr.agent] hears the button: only the one whose patch holds the balloon answers
            if (findBalloon(canvas(), token, 0).first) input("/fix " + token);
            return;
        }
        // with a text field or the native capture, the same presses would be typed twice
        if (!editing_ || tk_entry_active_ || native_editor_ || keymon_on_) return;
        if (id == kKey) {
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                const int code = static_cast<int>(atom_getfloat(&argv[0]));
                const double now = clock_getlogicaltime();
                if (duplicateKey(kKey, code)) {
                    if (echo_used_) noteConsumed(code, now);
                } else if (handleKeyCode(code)) {
                    echo_used_ = true;
                    noteConsumed(code, now);
                }
            }
        } else if (id == kKeyName || id == kLuaKeys) {
            if (argc < 2 || argv[0].a_type != A_FLOAT) return;
            const bool down = atom_getfloat(&argv[0]) != 0.0f;
            const std::string name = gramsci::AtomValue::fromAtom(argv[1]).raw;
            if (name == "Control_L" || name == "Control_R" || name == "Meta_L" || name == "Meta_R" ||
                name == "Super_L" || name == "Super_R") { ctrl_down_ = down; return; }
            if (!down) return;
            const double now = clock_getlogicaltime();
            const int code = nameToCode(name);
            // the name of the press #key has just delivered (another key in the same instant is not it)
            if (key_consumed_time_ == now && (code == 0 || sameKey(code, key_consumed_code_))) {
                key_consumed_time_ = -1.0;
                return;
            }
            if (code == 0 || !duplicateKey(id, code)) { handleKeyName(name); echo_used_ = true; }
        }
    }

    void noteConsumed(int code, double now) {
        key_consumed_time_ = now;
        key_consumed_code_ = code;
    }

    static bool sameKey(int a, int b) {
        auto norm = [](int c) { return c == 13 ? 10 : c < 128 ? std::tolower(c) : c; };
        return norm(a) == norm(b);
    }

    void sizeTo(float w, float h) {
        setSize(w, h);
        expected_w_ = width();
        expected_h_ = height();
    }

    void savedSize(int& w, int& h) const {
        w = static_cast<int>(std::round(base_w_));
        h = static_cast<int>(std::round(base_h_));
    }

    void onResized(int w, int h) {
        if (w == expected_w_ && h == expected_h_) return;
        const bool wasGrowOpen = (popup_ != PopupKind::None && grow_mode_);
        if (popup_ != PopupKind::None) closePopupNoResize();
        base_w_ = std::max(200.0f, static_cast<float>(w));
        if (!wasGrowOpen) base_h_ = std::max(54.0f, static_cast<float>(h));
        sizeTo(base_w_, base_h_);
        if (tk_entry_active_) positionTkEntry();
        repaint(gramsci::LAYER_ALL);
    }

    void onVis(bool vis) {
        visible_ = vis;
        if (!vis) {
            stopInlineEdit(false);
            if (popup_ != PopupKind::None) closePopup();
        }
        updateSpinner();
    }

    // ------------------------------------------------------------------ drawing

    struct Rect {
        float x, y, w, h;
        bool contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    };
    static constexpr float kHeaderH = 24.0f, kSelectorH = 23.0f, kSegW = 46.0f;

    std::string activeBackend() const { return shown_backend_.empty() ? backend_ : shown_backend_; }
    std::string activeModel() const { return shown_backend_.empty() ? model_ : shown_model_; }

    bool showInlineRow() const { return inline_mode_ && base_h_ >= 72.0f; }
    bool showSelectorRow() const { return inline_mode_ ? base_h_ >= 96.0f : base_h_ >= 70.0f; }
    bool showLogArea() const { return inline_mode_ ? base_h_ >= 132.0f : base_h_ >= 106.0f; }
    Rect logBox() const {
        const float top = kHeaderH + (showSelectorRow() ? kSelectorH : 0.0f) + 5.0f;
        const float bottom = base_h_ - (showInlineRow() ? 28.0f : 0.0f) - 22.0f;
        return {6.0f, top, std::max(40.0f, base_w_ - 12.0f), std::max(24.0f, bottom - top)};
    }
    float statusTop() const {
        if (showLogArea()) return logBox().y + logBox().h;
        return kHeaderH + (showSelectorRow() ? kSelectorH : 0.0f);
    }
    // the status line sits between the header/selector/log and the input field (or the bottom of the box)
    float statusY() const {
        const float bottom = base_h_ - (showInlineRow() ? 28.0f : 0.0f);
        return (statusTop() + bottom) * 0.5f + 0.5f;
    }
    Rect viewSwitch() const { return {base_w_ - 2.0f * kSegW - 7.0f, 4.0f, 2.0f * kSegW + 2.0f, 18.0f}; }
    Rect viewSegment(int i) const {
        const Rect r = viewSwitch();
        return {r.x + 1.0f + i * kSegW, r.y + 1.0f, kSegW, r.h - 2.0f};
    }
    Rect agentButton() const {
        const float avail = base_w_ - 16.0f;
        const float aw = std::clamp(std::round(avail * 0.40f), 74.0f, 130.0f);
        return {6.0f, kHeaderH + 4.0f, aw, 18.0f};
    }
    Rect modelButton() const {
        const Rect a = agentButton();
        const float x = a.x + a.w + 4.0f;
        return {x, a.y, std::max(54.0f, base_w_ - 6.0f - x), 18.0f};
    }
    Rect gearButton() const { return {viewSwitch().x - 23.0f, 4.0f, 19.0f, 18.0f}; }
    // the permission row, in place of the status; a question about opening the object comes first
    bool showHeld() const { return held_count_ > 0 && offer_name_.empty() && state_ != "busy"; }
    Rect allowButton() const { return {base_w_ - 92.0f, statusY() - 10.0f, 62.0f, 20.0f}; }
    Rect windowButton() const { return {base_w_ - 94.0f, statusY() - 10.0f, 88.0f, 20.0f}; }
    Rect openButton() const { return {base_w_ - 78.0f, statusY() - 10.0f, 48.0f, 20.0f}; }
    Rect laterButton() const { return {base_w_ - 26.0f, statusY() - 10.0f, 20.0f, 20.0f}; }
    Rect sendButton() const { return {base_w_ - 32.0f, base_h_ - 26.0f, 26.0f, 20.0f}; }
    Rect inputBox() const { return {6.0f, base_h_ - 26.0f, std::max(40.0f, base_w_ - 42.0f), 20.0f}; }

    std::string fit(const std::string& text, float room, float fs) const {
        std::string line = text.substr(0, text.find('\n'));
        if (textWidth(line, fs) <= room) return line;
        while (!line.empty() && textWidth(line + "...", fs) > room) {
            do { line.pop_back(); } while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80);
        }
        return line + "...";
    }

    void centered(gramsci::Graphics& g, const Rect& r, const std::string& label, float fs) {
        const float tw = textWidth(label, fs);
        drawTextCY(g, label, r.x + std::max(2.0f, (r.w - tw) * 0.5f), r.y + r.h * 0.5f, tw + 4.0f, fs);
    }

    // filled: the action to take (accent); otherwise a raised piece
    void piece(gramsci::Graphics& g, const Rect& r, bool filled) {
        g.setColor(filled ? c_accent : c_raised);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 4.0f);
        if (!filled) {
            g.setColor(c_border);
            g.strokeRoundedRect(r.x, r.y, r.w, r.h, 4.0f, 1.0f);
        }
        g.setColor(filled ? c_on_accent : c_fg);
    }
    void button(gramsci::Graphics& g, const Rect& r, const std::string& label, bool filled) {
        piece(g, r, filled);
        centered(g, r, label, 9.5f);
    }
    void iconButton(gramsci::Graphics& g, const Rect& r, const char* icon, bool filled, bool solid = false) {
        piece(g, r, filled);
        if (!filled) g.setColor(c_dim);   // an action with nothing to act on
        const float size = solid ? 10.0f : 13.0f;
        g.drawLucideIcon(icon, r.x + (r.w - size) * 0.5f, r.y + (r.h - size) * 0.5f, size, 1.5f, solid);
    }

    // the two views, one of them lit (as gr.tab)
    void drawViewSwitch(gramsci::Graphics& g) {
        const Rect r = viewSwitch();
        g.setColor(c_well);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 5.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(r.x, r.y, r.w, r.h, 5.0f, 1.0f);
        for (int i = 0; i < 2; ++i) {
            const Rect seg = viewSegment(i);
            const bool on = (i == 0) == inline_mode_;
            if (on) {
                g.setColor(c_accent);
                g.fillRoundedRect(seg.x, seg.y, seg.w, seg.h, 4.0f);
            }
            g.setColor(on ? c_on_accent : c_dim);
            centered(g, seg, i == 0 ? "Inline" : "Window", 9.0f);
        }
    }

    void drawSpinner(gramsci::Graphics& g, float cx, float cy, float r) {
        g.setColor(c_dim.withAlpha(0.28f));
        g.strokeEllipse(cx - r, cy - r, r * 2.0f, r * 2.0f, 1.5f);
        gramsci::Path arc;
        constexpr int kSegs = 12;
        constexpr float kSpan = 2.25f;
        for (int i = 0; i <= kSegs; ++i) {
            const float a = spin_angle_ + kSpan * (static_cast<float>(i) / kSegs);
            const float px = cx + std::cos(a) * r;
            const float py = cy + std::sin(a) * r;
            if (i == 0) arc.moveTo(px, py);
            else arc.lineTo(px, py);
        }
        g.setColor(c_accent);
        g.strokePath(arc, 1.7f);
    }

    void drawSelector(gramsci::Graphics& g, const Rect& r, const std::string& label, bool dimLabel, bool open) {
        g.setColor(c_raised);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 4.0f);
        g.setColor(open ? c_accent : c_border);
        g.strokeRoundedRect(r.x, r.y, r.w, r.h, 4.0f, 1.0f);
        const float fs = 9.0f;
        const float pad = 6.0f;
        const float iconSz = 10.0f;
        const float maxW = std::max(8.0f, r.w - pad * 2.0f - iconSz - 2.0f);
        g.setColor(dimLabel ? c_dim : c_fg);
        drawTextCY(g, fit(label, maxW, fs), r.x + pad, r.y + r.h * 0.5f, maxW + 4.0f, fs);
        g.setColor(open ? c_accent : c_dim);
        g.drawLucideIcon(open ? "chevron-up" : "chevron-down", r.x + r.w - iconSz - 4.0f,
                         r.y + (r.h - iconSz) * 0.5f, iconSz, 1.6f);
    }

    void draw(gramsci::Graphics& g) {
        const float w = base_w_, h = base_h_;
        g.setColor(c_bg);
        g.fillRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 5.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 5.0f, 1.0f);
        g.setColor(c_grid);
        g.drawLine(1.0f, kHeaderH + 1.0f, w - 1.0f, kHeaderH + 1.0f, 1.0f);

        // header: name, place/AI info and the view switch
        const float y1 = kHeaderH * 0.5f + 1.0f;
        const float prefix = textWidth("gr.", 11.0f), rest = textWidth("agent", 11.0f), left = 8.0f + prefix + rest + 8.0f;
        g.setColor(c_brand);
        drawTextCY(g, "gr.", 8.0f, y1, prefix + 4.0f, 11.0f);
        g.setColor(c_fg);
        drawTextCY(g, "agent", 8.0f + prefix, y1, rest + 4.0f, 11.0f);
        const float room = gearButton().x - left - 6.0f;
        if (showSelectorRow()) {
            if ((shown_place_ == "local" || shown_place_ == "cloud" || shown_place_ == "network") && room > 32.0f) {
                const std::string badge = fit(shown_place_, room - 10.0f, 8.5f);
                const float bw = textWidth(badge, 8.5f) + 10.0f;
                g.setColor(c_well);
                g.fillRoundedRect(left, y1 - 7.5f, bw, 15.0f, 3.5f);
                g.setColor(c_border);
                g.strokeRoundedRect(left, y1 - 7.5f, bw, 15.0f, 3.5f, 0.8f);
                g.setColor(shown_place_ == "local" ? c_play : c_dim);
                drawTextCY(g, badge, left + 5.0f, y1, bw - 6.0f, 8.5f);
            }
        } else if (room > 20.0f) {
            std::string who = activeBackend();
            const std::string model = activeModel();
            if (who.empty()) who = "default AI";
            if (shown_place_ == "local" || shown_place_ == "cloud" || shown_place_ == "network") who = shown_place_ + ": " + who;
            if (!model.empty()) who += " / " + model;
            g.setColor(c_dim);
            drawTextCY(g, fit(who, room, 9.0f), left, y1, room + 4.0f, 9.0f);
        }
        drawViewSwitch(g);
        const Rect gear = gearButton();
        g.setColor(c_dim);
        g.drawLucideIcon("settings", gear.x + 3.0f, gear.y + 2.5f, 13.0f, 1.5f);

        if (showSelectorRow()) {
            g.setColor(c_grid);
            g.drawLine(1.0f, kHeaderH + kSelectorH + 1.0f, w - 1.0f, kHeaderH + kSelectorH + 1.0f, 1.0f);
            const std::string b = activeBackend();
            const std::string m = activeModel();
            const Rect ar = agentButton(), mr = modelButton();
            drawSelector(g, ar, b.empty() ? "default AI" : b, b.empty(), popup_ == PopupKind::Agent);
            drawSelector(g, mr, m.empty() ? (mr.w < 105.0f ? "default" : "default model") : m,
                         m.empty(), popup_ == PopupKind::Model);
        }

        if (showLogArea()) drawLogArea(g);

        // status, or the question about the object just created
        const float y2 = statusY();
        const float right = showInlineRow() ? w - 8.0f : windowButton().x - 6.0f;
        if (!offer_name_.empty()) {
            g.setColor(c_fg);
            const float space = openButton().x - 14.0f;
            drawTextCY(g, fit("Open " + offer_name_ + "?", space, 10.0f), 8.0f, y2, space + 4.0f, 10.0f);
            button(g, openButton(), "Open", true);
            iconButton(g, laterButton(), "x", false);
        } else if (showHeld()) {
            g.setColor(c_fg);
            const float space = allowButton().x - 14.0f;
            const std::string what = held_mode_ == "disarm" ? std::to_string(held_count_) + " blocked" : "Needs permission";
            drawTextCY(g, fit(what, space, 10.0f), 8.0f, y2, space + 4.0f, 10.0f);
            button(g, allowButton(), held_mode_ == "disarm" ? "Activate" : "Create", true);
            iconButton(g, laterButton(), "x", false);
        } else {
            const bool isBusy = state_ == "busy";
            if (isBusy) {
                drawSpinner(g, 12.0f, y2, 4.5f);
            } else {
                const gramsci::Color dot = state_ == "error" ? c_rec
                                         : state_ == "ready" ? c_play : c_dim;
                g.setColor(dot);
                g.fillEllipse(8.0f, y2 - 3.0f, 6.0f, 6.0f);
            }
            g.setColor(state_ == "error" ? c_fg : c_dim);
            std::string text = status_;
            if (text.empty()) text = inline_mode_ ? "type a request below, or /help" : "talk in the window";
            if (state_ == "error") text = "error: " + text;
            const float tx = isBusy ? 22.0f : 20.0f;
            drawTextCY(g, fit(text, right - tx, 10.0f), tx, y2, right - tx + 4.0f, 10.0f);
            if (!inline_mode_) button(g, windowButton(), "Open window", true);
        }

        if (showInlineRow()) {
            drawInlineField(g);
            const bool busy = state_ == "busy";
            iconButton(g, sendButton(), busy ? "square" : "arrow-up", busy || !inline_text_.empty() || editing_, busy);
        }

        if (popup_ != PopupKind::None && grow_mode_) drawPopup(g, popupLayout());
    }

    void drawOverlay(gramsci::Graphics& g) {
        if (popup_ == PopupKind::None) return;
        const PopupLayout L = popupLayout();
        g.translate(-std::floor(L.px), -std::floor(L.py));
        drawPopup(g, L);
    }

    void drawPopup(gramsci::Graphics& g, const PopupLayout& L) {
        g.setColor(c_raised);
        g.fillRoundedRect(L.px, L.py, L.pw, L.ph, 5.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(L.px + 0.5f, L.py + 0.5f, L.pw - 1.0f, L.ph - 1.0f, 5.0f, 1.0f);

        const float fs = 9.5f;
        const float isz = 11.0f;
        const float gutter = isz + 6.0f;
        const int n = static_cast<int>(popup_items_.size());

        for (const PopupRow& row : L.rows) {
            const PopupItem& it = popup_items_[static_cast<size_t>(row.idx)];
            const float cy = row.y + row.h * 0.5f;
            if (it.separator) {
                g.setColor(c_grid);
                g.drawLine(L.px + 8.0f, cy, L.px + L.pw - 8.0f, cy, 1.0f);
                continue;
            }
            if (row.idx == popup_hover_ && it.enabled) {
                g.setColor(c_accent.withAlpha(0.20f));
                g.fillRoundedRect(L.px + 3.0f, row.y + 1.0f, L.pw - 6.0f, row.h - 2.0f, 4.0f);
            }
            if (it.checked) {
                g.setColor(c_accent);
                g.drawLucideIcon("check", L.px + 7.0f, cy - isz * 0.5f, isz, 1.8f);
            }
            g.setColor(!it.enabled ? c_dim : it.checked ? c_accent : c_fg);
            const float tx = L.px + 8.0f + gutter;
            const float maxW = std::max(10.0f, L.pw - 16.0f - gutter);
            drawTextCY(g, fit(it.label, maxW, fs), tx, cy, maxW + 4.0f, fs);
        }

        if (L.arrows) {
            const float asz = L.arrowH * 0.7f;
            const bool canUp = popup_scroll_ > 0;
            const bool canDown = popup_scroll_ + static_cast<int>(L.rows.size()) < n;
            g.setColor(canUp ? c_fg : c_dim.withAlpha(0.45f));
            g.drawLucideIcon("chevron-up", L.px + L.pw * 0.5f - asz * 0.5f, L.upY + (L.arrowH - asz) * 0.5f, asz, 1.6f);
            g.setColor(canDown ? c_fg : c_dim.withAlpha(0.45f));
            g.drawLucideIcon("chevron-down", L.px + L.pw * 0.5f - asz * 0.5f, L.downY + (L.arrowH - asz) * 0.5f, asz, 1.6f);
        }
    }

    // ------------------------------------------------------------------ compact reply log

    static constexpr float kLogFs = 9.0f, kLogLineH = 12.0f, kLogPad = 4.0f, kLogBarW = 12.0f;

    void appendLog(const std::string& role, std::string text) {
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        if (text.empty()) return;
        {
            gramsci::StateLock lk(stateMutex());
            log_.push_back({role, std::move(text)});
            if (log_.size() > 60) log_.erase(log_.begin());
            if (log_at_bottom_) log_scroll_ = 0x3FFFFFFF;
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void clearLog() {
        {
            gramsci::StateLock lk(stateMutex());
            log_.clear();
            log_scroll_ = 0;
            log_at_bottom_ = true;
            log_dragging_ = false;
        }
        repaint(gramsci::LAYER_MAIN);
    }

    std::vector<WrappedLine> wrapLogLines(float maxW) const {
        std::vector<WrappedLine> out;
        auto pushToken = [&](const std::string& role, std::string& cur, const std::string& tok) {
            const std::string cand = cur.empty() ? tok : (cur + " " + tok);
            if (textWidth(cand, kLogFs) <= maxW) {
                cur = cand;
                return;
            }
            if (!cur.empty()) {
                out.push_back({role, cur});
                cur.clear();
            }
            if (textWidth(tok, kLogFs) <= maxW) {
                cur = tok;
                return;
            }
            size_t pos = 0;
            while (pos < tok.size()) {
                size_t end = nextUtf8(tok, pos);
                while (end < tok.size()) {
                    const size_t nxt = nextUtf8(tok, end);
                    if (textWidth(tok.substr(pos, nxt - pos), kLogFs) > maxW) break;
                    end = nxt;
                }
                if (end < tok.size()) {
                    out.push_back({role, tok.substr(pos, end - pos)});
                } else {
                    cur = tok.substr(pos);
                }
                pos = end;
            }
        };
        std::string previous;
        for (const LogEntry& e : log_) {
            // like a terminal: a blank line before each new question, and before the first reply after it
            if (!out.empty() && (e.role == "user" || (previous == "user" && e.role != "user")))
                out.push_back({e.role, ""});
            previous = e.role;
            bool firstPara = true;
            size_t start = 0;
            while (start <= e.text.size()) {
                size_t nl = e.text.find('\n', start);
                if (nl == std::string::npos) nl = e.text.size();
                std::string para = e.text.substr(start, nl - start);
                if (!para.empty() && para.back() == '\r') para.pop_back();
                if (firstPara && e.role == "user") para = "> " + para;
                firstPara = false;
                if (para.empty()) {
                    out.push_back({e.role, ""});
                } else {
                    std::istringstream in(para);
                    std::string word, cur;
                    while (in >> word) pushToken(e.role, cur, word);
                    if (!cur.empty() || para.find_first_not_of(" \t") == std::string::npos)
                        out.push_back({e.role, cur});
                }
                if (nl == e.text.size()) break;
                start = nl + 1;
            }
        }
        return out;
    }

    void logMetrics(const Rect& r, std::vector<WrappedLine>& lines, int& visLines, int& maxScroll, int& first) const {
        visLines = std::max(1, static_cast<int>(std::floor((r.h - kLogPad * 2.0f) / kLogLineH)));
        lines = wrapLogLines(std::max(20.0f, r.w - 12.0f));
        if (static_cast<int>(lines.size()) > visLines)
            lines = wrapLogLines(std::max(20.0f, r.w - 12.0f - kLogBarW));
        maxScroll = std::max(0, static_cast<int>(lines.size()) - visLines);
        first = log_at_bottom_ ? maxScroll : std::clamp(log_scroll_, 0, maxScroll);
    }

    void scrollLogTo(int pos, int maxScroll) {
        log_scroll_ = std::clamp(pos, 0, std::max(0, maxScroll));
        log_at_bottom_ = (log_scroll_ >= maxScroll);
        repaint(gramsci::LAYER_MAIN);
    }

    void drawLogArea(gramsci::Graphics& g) {
        const Rect r = logBox();
        g.setColor(c_well);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 4.0f);
        g.setColor(c_grid);
        g.strokeRoundedRect(r.x, r.y, r.w, r.h, 4.0f, 1.0f);

        if (log_.empty()) {
            g.setColor(c_dim);
            drawTextCY(g, fit("Replies appear here.", r.w - 12.0f, kLogFs),
                       r.x + 6.0f, r.y + kLogPad + kLogLineH * 0.5f, r.w - 10.0f, kLogFs);
            return;
        }

        std::vector<WrappedLine> lines;
        int visLines = 1, maxScroll = 0, first = 0;
        logMetrics(r, lines, visLines, maxScroll, first);
        const int total = static_cast<int>(lines.size());
        const float textW = std::max(16.0f, r.w - 12.0f - (maxScroll > 0 ? kLogBarW : 0.0f));

        for (int i = 0; i < visLines && first + i < total; ++i) {
            const WrappedLine& ln = lines[static_cast<size_t>(first + i)];
            if (ln.text.empty()) continue;
            const gramsci::Color col = ln.role == "error" ? c_rec
                                     : ln.role == "user"  ? c_accent
                                     : (ln.role == "system" || ln.role == "command") ? c_dim : c_fg;
            g.setColor(col);
            const float cy = r.y + kLogPad + (i + 0.5f) * kLogLineH;
            drawTextCY(g, ln.text, r.x + 6.0f, cy, textW + 4.0f, kLogFs);
        }

        if (maxScroll > 0) {
            const float bx = r.x + r.w - kLogBarW;
            const float iconSz = 9.0f;
            g.setColor(first > 0 ? c_fg : c_dim.withAlpha(0.45f));
            g.drawLucideIcon("chevron-up", bx + (kLogBarW - iconSz) * 0.5f, r.y + 3.0f, iconSz, 1.4f);
            g.setColor(first < maxScroll ? c_fg : c_dim.withAlpha(0.45f));
            g.drawLucideIcon("chevron-down", bx + (kLogBarW - iconSz) * 0.5f, r.y + r.h - 3.0f - iconSz, iconSz, 1.4f);

            const float trackTop = r.y + 14.0f, trackH = r.h - 28.0f;
            if (trackH >= 8.0f) {
                const float thumbH = std::max(8.0f, trackH * (static_cast<float>(visLines) / total));
                const float thumbY = trackTop + (trackH - thumbH) * (static_cast<float>(first) / maxScroll);
                g.setColor(c_dim.withAlpha(0.45f));
                g.fillRoundedRect(bx + 4.0f, thumbY, 4.0f, thumbH, 2.0f);
            }
        }
    }

    void drawInlineField(gramsci::Graphics& g) {
        const Rect r = inputBox();
        g.setColor(c_well);
        g.fillRoundedRect(r.x, r.y, r.w, r.h, 4.0f);
        g.setColor(editing_ ? c_accent : c_grid);
        g.strokeRoundedRect(r.x, r.y, r.w, r.h, 4.0f, editing_ ? 1.5f : 1.0f);

        // When the native Tk entry or PlugData editor is overlaid, it draws the text and cursor itself
        if (tk_entry_active_ || native_editor_) return;

        const float fs = 10.0f;
        const float pad = 6.0f;
        const float room = std::max(10.0f, r.w - pad * 2.0f);
        const float cy = r.y + r.h * 0.5f;

        if (inline_text_.empty() && !editing_) {
            g.setColor(c_dim);
            drawTextCY(g, fit("Ask or /explain, /fix, /undo...", room, fs), r.x + pad, cy, room + 4.0f, fs);
            return;
        }

        // Compute visible slice of inline_text_ so that cursor_ stays in view
        const size_t cur = std::min(cursor_, inline_text_.size());
        size_t start = 0;
        while (start < cur && textWidth(inline_text_.substr(start, cur - start), fs) > room - 4.0f)
            start = nextUtf8(inline_text_, start);
        size_t end = cur;
        while (end < inline_text_.size()) {
            const size_t next = nextUtf8(inline_text_, end);
            if (textWidth(inline_text_.substr(start, next - start), fs) > room) break;
            end = next;
        }
        const std::string visible = inline_text_.substr(start, end - start);
        const float visW = textWidth(visible, fs);

        if (editing_ && select_all_ && !visible.empty()) {
            g.setColor(c_accent.withAlpha(0.28f));
            g.fillRoundedRect(r.x + pad - 1.0f, r.y + 3.0f, std::min(room + 2.0f, visW + 2.0f), r.h - 6.0f, 2.0f);
        }

        if (!visible.empty()) {
            g.setColor(c_fg);
            drawTextCY(g, visible, r.x + pad, cy, room + 4.0f, fs);
        }

        if (editing_) {
            const float cx = r.x + pad + textWidth(inline_text_.substr(start, cur - start), fs);
            g.setColor(c_accent);
            g.drawLine(cx, r.y + 4.0f, cx, r.y + r.h - 4.0f, 1.5f);
        }
    }

    void mousePressed(float x, float y, int, int) {
        press_time_ = sys_getrealtime();
        if (popup_ != PopupKind::None) {
            armPopupTimeout();
            const PopHit h = hitPopup(x, y);
            if (h.kind == PopHitKind::Up) {
                scrollPopupBy(-popupPageStep());
                return;
            }
            if (h.kind == PopHitKind::Down) {
                scrollPopupBy(popupPageStep());
                return;
            }
            if (h.kind == PopHitKind::Item) {
                if (popup_items_[static_cast<size_t>(h.idx)].enabled) activatePopupItem(h.idx);
                return;
            }
            if (h.kind == PopHitKind::Popup) return;
            if (showSelectorRow() && agentButton().contains(x, y)) {
                if (popup_ == PopupKind::Agent) closePopup();
                else openPopup(PopupKind::Agent);
                return;
            }
            if (showSelectorRow() && modelButton().contains(x, y)) {
                if (popup_ == PopupKind::Model) closePopup();
                else openPopup(PopupKind::Model);
                return;
            }
            closePopup();
            return;
        }
        if (showSelectorRow() && agentButton().contains(x, y)) {
            openPopup(PopupKind::Agent);
            popup_press_opened_ = true;
            return;
        }
        if (showSelectorRow() && modelButton().contains(x, y)) {
            openPopup(PopupKind::Model);
            popup_press_opened_ = true;
            return;
        }
        if (gearButton().contains(x, y)) {
            stopInlineEdit(false);
            openPreferences();
        } else if (viewSegment(0).contains(x, y)) {
            setInlineMode(true);
        } else if (viewSegment(1).contains(x, y)) {
            setInlineMode(false);
            showWindow();
        } else if (showHeld() && allowButton().contains(x, y)) {
            stopInlineEdit(false);
            input("/apply");
        } else if (showHeld() && laterButton().contains(x, y)) {
            stopInlineEdit(false);
            input("/discard");
        } else if (!inline_mode_ && offer_name_.empty() && !showHeld() && windowButton().contains(x, y)) {
            showWindow();
        } else if (!offer_name_.empty() && openButton().contains(x, y)) {
            stopInlineEdit(false);
            openOffer();
        } else if (!offer_name_.empty() && laterButton().contains(x, y)) {
            stopInlineEdit(false);
            clearOffer();
        } else if (showInlineRow() && sendButton().contains(x, y)) {
            if (state_ == "busy") {
                stopInlineEdit(false);
                input("/stop");
            } else {
                submitInline();
            }
        } else if (showLogArea() && logBox().contains(x, y)) {
            stopInlineEdit(false);
            const Rect r = logBox();
            std::vector<WrappedLine> lines;
            int visLines = 1, maxScroll = 0, first = 0;
            logMetrics(r, lines, visLines, maxScroll, first);
            if (maxScroll > 0) {
                const bool onBar = x >= r.x + r.w - kLogBarW - 2.0f;
                if (onBar && y < r.y + 15.0f) {
                    scrollLogTo(first - 2, maxScroll);
                } else if (onBar && y > r.y + r.h - 15.0f) {
                    scrollLogTo(first + 2, maxScroll);
                } else {
                    log_dragging_ = true;
                    log_drag_y0_ = y;
                    log_drag_scroll0_ = first;
                }
            }
        } else if (showInlineRow() && inputBox().contains(x, y)) {
            startInlineEdit(x - (inputBox().x + 6.0f));
        } else if (editing_) {
            stopInlineEdit(false);
        }
    }

    void mouseMoved(float x, float y, int) {
        if (popup_ == PopupKind::None) return;
        armPopupTimeout();
        updatePopupHover(x, y);
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (log_dragging_) {
            const Rect r = logBox();
            std::vector<WrappedLine> lines;
            int visLines = 1, maxScroll = 0, first = 0;
            logMetrics(r, lines, visLines, maxScroll, first);
            if (maxScroll > 0) {
                const int dLines = static_cast<int>(std::round((y - log_drag_y0_) / kLogLineH));
                scrollLogTo(log_drag_scroll0_ + dLines, maxScroll);
            }
            return;
        }
        if (popup_ == PopupKind::None) return;
        armPopupTimeout();
        updatePopupHover(x, y);
    }

    void mouseReleased(float x, float y, int) {
        log_dragging_ = false;
        if (!popup_press_opened_) return;
        popup_press_opened_ = false;
        if (popup_ == PopupKind::None) return;
        const PopHit h = hitPopup(x, y);
        if (h.kind == PopHitKind::Item && popup_items_[static_cast<size_t>(h.idx)].enabled)
            activatePopupItem(h.idx);
    }

    // ------------------------------------------------------------------ busy spinner

    void updateSpinner() {
        if (!spin_clock_) return;
        if (state_ == "busy" && visible_ && sys_havegui()) {
            if (!spinning_) {
                spinning_ = true;
                spin_start_ = sys_getrealtime();
                spin_angle_ = 0.0f;
                clock_delay(spin_clock_, 50.0);
            }
        } else {
            spinning_ = false;
            clock_unset(spin_clock_);
        }
    }

    static void onSpinTick(PxAgent* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->spinning_ || self->state_ != "busy" || !self->visible_) {
            self->spinning_ = false;
            return;
        }
        const double elapsed = sys_getrealtime() - self->spin_start_;
        self->spin_angle_ = static_cast<float>(std::fmod(elapsed * 6.2831853 * 1.15, 6.2831853));
        self->repaint(gramsci::LAYER_MAIN);
        if (self->spin_clock_) clock_delay(self->spin_clock_, 50.0);
    }

    // ------------------------------------------------------------------ selector popups

    static constexpr int kMaxPopVis = 8;
    static constexpr float kPopRowH = 20.0f, kPopSepH = 8.0f;

    static bool isDynamicBackend(const std::string& b) {
        return !b.empty() && b != "claude" && b != "gemini" && b != "command";
    }

    static std::vector<std::string> staticModelsFor(const std::string& b) {
        if (b == "claude") return {"fable", "opus", "sonnet", "haiku"};
        if (b == "gemini") return {"auto", "pro", "flash"};
        return {};
    }

    void buildPopupItems() {
        popup_items_.clear();
        if (popup_ == PopupKind::Agent) {
            const std::string cur = activeBackend();
            bool seenCur = cur.empty();
            for (const std::string& b : backends_) {
                if (b == cur) seenCur = true;
                popup_items_.push_back({b, b, PopupAction::Select, false, true, b == cur});
            }
            if (!seenCur) popup_items_.push_back({cur, cur, PopupAction::Select, false, true, true});
            return;
        }
        if (popup_ != PopupKind::Model) return;
        const std::string b = activeBackend();
        const std::string cur = activeModel();
        popup_items_.push_back({"default", "", PopupAction::Select, false, true, cur.empty()});

        std::vector<std::string> list;
        const auto it = models_cache_.find(b);
        if (it != models_cache_.end()) list = it->second;
        else list = staticModelsFor(b);

        if (!cur.empty() && std::find(list.begin(), list.end(), cur) == list.end())
            popup_items_.push_back({cur, cur, PopupAction::Select, false, true, true});
        for (const std::string& m : list)
            popup_items_.push_back({m, m, PopupAction::Select, false, true, m == cur});

        if (models_loading_ || pending_models_fetch_) {
            popup_items_.push_back({"Loading models...", "", PopupAction::Select, false, false, false});
        } else if (list.empty() && isDynamicBackend(b) && models_failed_.count(b)) {
            popup_items_.push_back({"(no models found)", "", PopupAction::Select, false, false, false});
        }

        if (isDynamicBackend(b) || showInlineRow()) {
            popup_items_.push_back({"", "", PopupAction::Select, true, false, false});
            if (isDynamicBackend(b)) popup_items_.push_back({"Refresh models", "", PopupAction::Refresh, false, true, false});
            if (showInlineRow()) popup_items_.push_back({"Type model...", "", PopupAction::TypeCustom, false, true, false});
        }
    }

    int popupVisibleCount() const {
        const int n = static_cast<int>(popup_items_.size());
        return n > kMaxPopVis ? kMaxPopVis : n;
    }

    int popupPageStep() const { return std::max(1, kMaxPopVis / 2); }

    void clampPopupScroll() {
        const int maxScroll = std::max(0, static_cast<int>(popup_items_.size()) - popupVisibleCount());
        popup_scroll_ = std::clamp(popup_scroll_, 0, maxScroll);
    }

    PopupLayout popupLayout() const {
        PopupLayout L;
        if (popup_ == PopupKind::None) return L;
        const Rect anchor = (popup_ == PopupKind::Agent) ? agentButton() : modelButton();
        const float minW = (popup_ == PopupKind::Agent) ? 126.0f : 200.0f;
        L.pw = std::clamp(std::max(anchor.w, minW), anchor.w, std::max(anchor.w, base_w_ - 12.0f));
        L.px = (popup_ == PopupKind::Agent) ? anchor.x : std::max(6.0f, anchor.x + anchor.w - L.pw);
        L.py = anchor.y + anchor.h + 2.0f;

        const int n = static_cast<int>(popup_items_.size());
        const int vis = popupVisibleCount();
        const int first = std::clamp(popup_scroll_, 0, std::max(0, n - vis));
        const float pad = 4.0f;
        L.arrows = vis < n;
        L.arrowH = 15.0f;
        float y = L.py + pad;
        if (L.arrows) { L.upY = y; y += L.arrowH; }
        for (int i = first; i < first + vis; ++i) {
            const float rh = popup_items_[static_cast<size_t>(i)].separator ? kPopSepH : kPopRowH;
            L.rows.push_back({i, y, rh});
            y += rh;
        }
        if (L.arrows) { L.downY = y; y += L.arrowH; }
        L.ph = (y + pad) - L.py;
        return L;
    }

    PopHit hitPopup(float x, float y) const {
        PopHit r;
        if (popup_ == PopupKind::None) return r;
        const PopupLayout L = popupLayout();
        if (x < L.px || x >= L.px + L.pw || y < L.py || y >= L.py + L.ph) return r;
        r.kind = PopHitKind::Popup;
        if (L.arrows) {
            if (y >= L.upY && y < L.upY + L.arrowH) { r.kind = PopHitKind::Up; return r; }
            if (y >= L.downY && y < L.downY + L.arrowH) { r.kind = PopHitKind::Down; return r; }
        }
        for (const PopupRow& row : L.rows) {
            if (y >= row.y && y < row.y + row.h) {
                if (!popup_items_[static_cast<size_t>(row.idx)].separator) {
                    r.kind = PopHitKind::Item;
                    r.idx = row.idx;
                }
                return r;
            }
        }
        return r;
    }

    void applyPopupSize() {
        if (!grow_mode_) {
            sizeTo(base_w_, base_h_);
            if (popup_ != PopupKind::None && !popup_items_.empty()) {
                const PopupLayout L = popupLayout();
                setOverlay(true, static_cast<int>(std::floor(L.px)), static_cast<int>(std::floor(L.py)),
                           static_cast<int>(std::ceil(L.pw)) + 1, static_cast<int>(std::ceil(L.ph)) + 1);
            } else {
                setOverlay(false, 0, 0, 1, 1);
            }
            repaint(gramsci::LAYER_ALL);
            return;
        }
        float h = base_h_;
        if (popup_ != PopupKind::None && !popup_items_.empty()) {
            const PopupLayout L = popupLayout();
            h = std::max(base_h_, L.py + L.ph + 2.0f);
        }
        sizeTo(base_w_, h);
        repaint(gramsci::LAYER_ALL);
    }

    void openPopup(PopupKind kind) {
        stopInlineEdit(false);
        popup_ = kind;
        popup_hover_ = -1;
        popup_scroll_ = 0;
        popup_scroll_dir_ = 0;
        if (popup_scroll_clock_) clock_unset(popup_scroll_clock_);
        pending_models_fetch_ = false;
        armPopupTimeout();
        if (kind == PopupKind::Agent) {
            if (!host_.running()) ensureHost();
        } else if (kind == PopupKind::Model) {
            if (!host_.running()) ensureHost();
            const std::string b = activeBackend();
            if (b.empty()) {
                pending_models_fetch_ = true;
            } else if (isDynamicBackend(b) && models_cache_.find(b) == models_cache_.end() && host_.running()) {
                models_loading_ = true;
                send({"models"});
            }
        }
        buildPopupItems();
        const int vis = popupVisibleCount();
        for (int i = 0; i < static_cast<int>(popup_items_.size()); ++i) {
            if (popup_items_[static_cast<size_t>(i)].checked && i >= vis) {
                popup_scroll_ = i - vis + 1;
                break;
            }
        }
        clampPopupScroll();
        applyPopupSize();
    }

    void closePopupNoResize() {
        popup_ = PopupKind::None;
        popup_hover_ = -1;
        popup_scroll_ = 0;
        popup_scroll_dir_ = 0;
        popup_press_opened_ = false;
        pending_models_fetch_ = false;
        if (popup_timeout_clock_) clock_unset(popup_timeout_clock_);
        if (popup_scroll_clock_) clock_unset(popup_scroll_clock_);
        if (!grow_mode_) setOverlay(false, 0, 0, 1, 1);
    }

    void closePopup() {
        if (popup_ == PopupKind::None) return;
        closePopupNoResize();
        applyPopupSize();
    }

    void scrollPopupBy(int delta) {
        const int old = popup_scroll_;
        popup_scroll_ += delta;
        clampPopupScroll();
        if (popup_scroll_ != old) {
            popup_hover_ = -1;
            applyPopupSize();
        }
    }

    void setPopupScrollDir(int dir) {
        if (dir == popup_scroll_dir_) return;
        popup_scroll_dir_ = dir;
        if (!popup_scroll_clock_) return;
        if (dir != 0) {
            scrollPopupBy(dir);
            clock_delay(popup_scroll_clock_, 270.0);
        } else {
            clock_unset(popup_scroll_clock_);
        }
    }

    void updatePopupHover(float x, float y) {
        const PopHit h = hitPopup(x, y);
        setPopupScrollDir(h.kind == PopHitKind::Up ? -1 : h.kind == PopHitKind::Down ? 1 : 0);
        const int nh = (h.kind == PopHitKind::Item && popup_items_[static_cast<size_t>(h.idx)].enabled) ? h.idx : -1;
        if (nh != popup_hover_) {
            popup_hover_ = nh;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void armPopupTimeout() {
        if (popup_ != PopupKind::None && popup_timeout_clock_) clock_delay(popup_timeout_clock_, 12000.0);
    }

    static void onPopupTimeout(PxAgent* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->popup_ != PopupKind::None) self->closePopup();
    }

    static void onPopupScrollTick(PxAgent* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->popup_ == PopupKind::None || self->popup_scroll_dir_ == 0) {
            self->popup_scroll_dir_ = 0;
            return;
        }
        const int before = self->popup_scroll_;
        self->scrollPopupBy(self->popup_scroll_dir_);
        if (self->popup_scroll_ == before) {
            self->popup_scroll_dir_ = 0;
            return;
        }
        if (self->popup_scroll_clock_) clock_delay(self->popup_scroll_clock_, 90.0);
    }

    void selectBackendFromPopup(const std::string& v) {
        closePopup();
        if (v == activeBackend()) {
            backend_ = v;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        backend_ = v;
        model_.clear();
        shown_backend_.clear();
        shown_model_.clear();
        shown_place_.clear();
        if (!v.empty()) send({"set", "backend", v});
        repaint(gramsci::LAYER_MAIN);
    }

    void selectModelFromPopup(const std::string& v) {
        closePopup();
        if (v == activeModel()) {
            model_ = v;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        model_ = v;
        shown_model_ = v;
        send({"set", "model", v.empty() ? "default" : v});
        repaint(gramsci::LAYER_MAIN);
    }

    void activatePopupItem(int idx) {
        if (idx < 0 || idx >= static_cast<int>(popup_items_.size())) return;
        const PopupItem it = popup_items_[static_cast<size_t>(idx)];
        if (!it.enabled) return;
        if (it.action == PopupAction::Refresh) {
            if (!ensureHost()) { closePopup(); return; }
            models_loading_ = true;
            models_failed_.erase(activeBackend());
            send({"models"});
            buildPopupItems();
            applyPopupSize();
            armPopupTimeout();
            return;
        }
        if (it.action == PopupAction::TypeCustom) {
            closePopup();
            if (!inline_mode_) setInlineMode(true);
            if (native_editor_) closeNativeEditor();
            inline_text_ = "/model ";
            cursor_ = inline_text_.size();
            startInlineEdit();
            syncTkEntryText();
            return;
        }
        if (popup_ == PopupKind::Agent) selectBackendFromPopup(it.value);
        else if (popup_ == PopupKind::Model) selectModelFromPopup(it.value);
    }

    // ------------------------------------------------------------------ inline text editing

    static size_t prevUtf8(const std::string& s, size_t pos) {
        if (pos == 0) return 0;
        pos = std::min(pos, s.size());
        do { --pos; } while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80);
        return pos;
    }

    static size_t nextUtf8(const std::string& s, size_t pos) {
        if (pos >= s.size()) return s.size();
        do { ++pos; } while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80);
        return pos;
    }

    void placeCursorAtX(float relX) {
        if (relX <= 0.0f || inline_text_.empty()) { cursor_ = 0; return; }
        const float fs = 10.0f;
        size_t pos = 0, best = 0;
        float bestDist = std::fabs(relX);
        while (pos < inline_text_.size()) {
            pos = nextUtf8(inline_text_, pos);
            const float d = std::fabs(textWidth(inline_text_.substr(0, pos), fs) - relX);
            if (d <= bestDist) { bestDist = d; best = pos; }
        }
        cursor_ = best;
    }

    void startInlineEdit(float clickRelX = -1.0f) {
        if (!inline_mode_) return;
        if (popup_ != PopupKind::None) closePopup();
        if (editing_owner_ && editing_owner_ != this) {
            PxAgent* prev = editing_owner_;
            gramsci::StateLock lk(prev->stateMutex());
            if (prev->editing_) prev->stopInlineEdit(false);
        }
        editing_owner_ = this;
        const bool wasEditing = editing_;
        editing_ = true;
        select_all_ = false;
        if (clickRelX >= 0.0f) placeCursorAtX(clickRelX);
        else if (!wasEditing) cursor_ = inline_text_.size();

        if (!isPlugDataBackend() && sys_havegui() && tkVisible() && canvas() && glist_isvisible(canvas())) {
            openTkEntry();
        } else if (!requestNativeEditor()) {
            startKeyCapture();
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void stopInlineEdit(bool clearText) {
        if (clearText) {
            inline_text_.clear();
            cursor_ = 0;
        }
        select_all_ = false;
        history_pos_ = -1;
        closeTkEntry();
        closeNativeEditor();
        stopKeyCapture();
        if (editing_owner_ == this) editing_owner_ = nullptr;
        if (editing_ || clearText) {
            editing_ = false;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void submitInline() {
        if (tk_entry_active_ && canvas() && glist_isvisible(canvas())) {
            // the text is in the Tk entry: it comes back as "_inline submit"
            pdgui_vmess("gramsci_agent_submit_now", "cr", glist_getcanvas(canvas()), bindName());
            return;
        }
        std::string text = inline_text_;
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.erase(text.begin());
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
            text.pop_back();
        if (text.empty()) {
            stopInlineEdit(true);
            return;
        }
        if (history_.empty() || history_.back() != text) {
            history_.push_back(text);
            if (history_.size() > 50) history_.erase(history_.begin());
        }
        stopInlineEdit(true);
        input(text);
    }

    void stepHistory(int dir) {
        if (history_.empty()) return;
        const int n = static_cast<int>(history_.size());
        if (history_pos_ < 0) {
            if (dir > 0) return;
            saved_draft_ = inline_text_;
            history_pos_ = n - 1;
        } else {
            history_pos_ += dir;
            if (history_pos_ < 0) history_pos_ = 0;
            else if (history_pos_ >= n) {
                history_pos_ = -1;
                inline_text_ = saved_draft_;
                cursor_ = inline_text_.size();
                select_all_ = false;
                syncTkEntryText();
                repaint(gramsci::LAYER_MAIN);
                return;
            }
        }
        inline_text_ = history_[static_cast<size_t>(history_pos_)];
        cursor_ = inline_text_.size();
        select_all_ = false;
        syncTkEntryText();
        repaint(gramsci::LAYER_MAIN);
    }

    // ---- Pd Vanilla Tk entry overlay (full OS keyboard, dead-keys/accents, clipboard, selection)

    static std::string hexEncode(const std::string& s) {
        static const char* kHex = "0123456789abcdef";
        std::string out = "x";
        for (unsigned char c : s) {
            out += kHex[c >> 4];
            out += kHex[c & 0x0F];
        }
        return out;
    }

    static void initTkEntryProcs() {
        static bool done = false;
        if (done) return;
        done = true;
        pdgui_vmess("eval", "r",
            "{"
            "proc gramsci_agent_hex {s} {"
              "set h [binary encode hex [encoding convertto utf-8 $s]];"
              "if {$h eq {}} {return x};"
              "set parts {};"
              "for {set k 0} {$k < [string length $h]} {incr k 400} {"
                "lappend parts x[string range $h $k [expr {$k+399}]]};"
              "return [join $parts]};"
            "proc gramsci_agent_unhex {h} {"
              "if {[string index $h 0] eq {x}} {set h [string range $h 1 end]};"
              "if {$h eq {}} {return {}};"
              "return [encoding convertfrom utf-8 [binary decode hex $h]]};"
            "proc gramsci_agent_send {target op w} {"
              "if {![winfo exists $w]} return;"
              "set h [gramsci_agent_hex [$w get]];"
              "pdsend \"$target _inline $op $h\"};"
            // The entry has no "all" and no toplevel in its bindtags: Pd must not see what is typed (a
            // Backspace would delete selected objects, Paste would paste boxes into the patch). The
            // editing events of Pd's menus are turned into the entry's own.
            "proc gramsci_agent_open {c target tag x y w h bg fg acc hex size} {"
              "set e $c.gragent_$target;"
              "gramsci_agent_close $c $target $tag;"
              "entry $e -bg $bg -fg $fg -insertbackground $acc -selectbackground $acc -selectforeground $bg "
                "-relief flat -bd 0 -highlightthickness 1 -highlightcolor $acc -highlightbackground $acc;"
              "catch {$e configure -font [list $::font_family -$size]};"
              "$e insert 0 [gramsci_agent_unhex $hex];"
              "$e icursor end;"
              "bindtags $e [list $e Entry];"
              "$c create window $x $y -anchor nw -width $w -height $h -window $e -tags [list $tag ${tag}_win];"
              "foreach k {Return KP_Enter} {"
                "bind $e <$k> \"[list gramsci_agent_send $target submit $e]; break\"};"
              "bind $e <Escape> \"[list gramsci_agent_send $target cancel $e]; break\";"
              "foreach {k op} {Up up Down down} {"
                "bind $e <$k> \"[list gramsci_agent_send $target sync $e]; [list pdsend \"$target _inline $op\"]; break\"};"
              "bind $e <KeyRelease> [list apply {{t w k} {"
                "if {$k ni {Up Down Return KP_Enter Escape}} {gramsci_agent_send $t sync $w}}} $target $e %K];"
              "bind $e <FocusOut> [list gramsci_agent_send $target blur $e];"
              "foreach {from to} {Paste Paste Copy Copy Cut Cut SelectAll SelectAll} {"
                "bind $e <<Edit|$from>> \"event generate %W <<$to>>; break\"};"
              "bind $e <<File|Save>> \"[list event generate $c <<File|Save>>]; break\";"
              // a click elsewhere on the patch ends the typing
              "if {{gramsci_agent_blur} ni [bindtags $c]} {"
                "bindtags $c [linsert [bindtags $c] 0 gramsci_agent_blur]};"
              "bind gramsci_agent_blur <ButtonPress> {focus %W};"
              "focus $e};"
            "proc gramsci_agent_set {c target hex} {"
              "set e $c.gragent_$target;"
              "if {![winfo exists $e]} return;"
              "$e delete 0 end;"
              "$e insert 0 [gramsci_agent_unhex $hex];"
              "$e icursor end};"
            "proc gramsci_agent_pos {c target tag x y w h size} {"
              "catch {$c.gragent_$target configure -font [list $::font_family -$size]};"
              "catch {$c coords ${tag}_win $x $y; $c itemconfigure ${tag}_win -width $w -height $h}};"
            "proc gramsci_agent_colors {c target bg fg acc} {"
              "set e $c.gragent_$target;"
              "if {[winfo exists $e]} {"
                "catch {$e configure -bg $bg -fg $fg -insertbackground $acc -selectbackground $acc "
                  "-selectforeground $bg -highlightcolor $acc -highlightbackground $acc}}};"
            "proc gramsci_agent_submit_now {c target} {"
              "gramsci_agent_send $target submit $c.gragent_$target};"
            "proc gramsci_agent_close {c target tag} {"
              "set e $c.gragent_$target;"
              "catch {$c delete ${tag}_win};"
              "if {[winfo exists $e]} {"
                "set focused [expr {[focus] eq $e}];"
                "bind $e <FocusOut> {};"
                "destroy $e;"
                "if {$focused} {catch {focus $c}}}}"
            "}");
    }

    void openTkEntry() {
        if (isPlugDataBackend() || !tkVisible() || !canvas() || !glist_isvisible(canvas())) return;
        initTkEntryProcs();
        t_canvas* cnv = glist_getcanvas(canvas());
        const Rect r = inputBox();
        const float hz = static_cast<float>(hostZoom(canvas()));
        const int x = text_xpix(&hdr.pd, canvas()) + static_cast<int>(std::round(r.x * hz));
        const int y = text_ypix(&hdr.pd, canvas()) + static_cast<int>(std::round(r.y * hz));
        const int w = static_cast<int>(std::round(r.w * hz));
        const int h = static_cast<int>(std::round(r.h * hz));
        const std::string hex = hexEncode(inline_text_);
        tk_entry_active_ = true;
        pdgui_vmess("gramsci_agent_open", "crr iiii ssss i",
                    cnv, bindName(), objectTag(), x, y, w, h,
                    c_well.toHex().c_str(), c_fg.toHex().c_str(), c_accent.toHex().c_str(), hex.c_str(), entryFontSize());
    }

    // Tk scales the entry with the window, but not its font
    int entryFontSize() const {
        return std::max(4, static_cast<int>(std::lround(12.0f * static_cast<float>(hostZoom(canvas())) * viewZoom())));
    }

    void onZoomChanged() { positionTkEntry(); }

    void positionTkEntry() {
        if (!tk_entry_active_ || isPlugDataBackend() || !tkVisible() || !canvas() || !glist_isvisible(canvas())) return;
        t_canvas* cnv = glist_getcanvas(canvas());
        const Rect r = inputBox();
        const float hz = static_cast<float>(hostZoom(canvas()));
        const int x = text_xpix(&hdr.pd, canvas()) + static_cast<int>(std::round(r.x * hz));
        const int y = text_ypix(&hdr.pd, canvas()) + static_cast<int>(std::round(r.y * hz));
        const int w = static_cast<int>(std::round(r.w * hz));
        const int h = static_cast<int>(std::round(r.h * hz));
        pdgui_vmess("gramsci_agent_pos", "crr iiii i", cnv, bindName(), objectTag(), x, y, w, h, entryFontSize());
    }

    void syncTkEntryText() {
        if (!tk_entry_active_ || isPlugDataBackend() || !tkVisible() || !canvas() || !glist_isvisible(canvas())) return;
        t_canvas* cnv = glist_getcanvas(canvas());
        const std::string hex = hexEncode(inline_text_);
        pdgui_vmess("gramsci_agent_set", "crs", cnv, bindName(), hex.c_str());
    }

    void updateTkEntryColors() {
        if (!tk_entry_active_ || isPlugDataBackend() || !tkVisible() || !canvas() || !glist_isvisible(canvas())) return;
        t_canvas* cnv = glist_getcanvas(canvas());
        pdgui_vmess("gramsci_agent_colors", "cr sss",
                    cnv, bindName(), c_well.toHex().c_str(), c_fg.toHex().c_str(), c_accent.toHex().c_str());
    }

    void closeTkEntry() {
        if (!tk_entry_active_) return;
        tk_entry_active_ = false;
        if (!isPlugDataBackend() && canvas() && glist_isvisible(canvas())) {
            t_canvas* cnv = glist_getcanvas(canvas());
            pdgui_vmess("gramsci_agent_close", "crr", cnv, bindName(), objectTag());
        }
    }

    // PlugData's own text field, opt-in: the released versions ignore the request. The answer is
    // "textedited <text> <1 Return | 2 focus lost | 0 cancelled>".
    bool requestNativeEditor() {
        if (!native_opt_ || !isPlugDataBackend() || !hdr.drawCallback()) return false;
        if (native_editor_) return true;
        stopKeyCapture();
        native_editor_ = true;
        const Rect r = inputBox();
        t_atom a[6];
        SETSYMBOL(&a[0], gensym(inline_text_.c_str()));
        SETFLOAT(&a[1], r.x);
        SETFLOAT(&a[2], r.y);
        SETFLOAT(&a[3], r.w);
        SETFLOAT(&a[4], r.h);
        SETFLOAT(&a[5], 10.0f);
        hdr.drawCallback()(this, -1, gensym("lua_edit_text"), 6, a);
        return true;
    }

    void closeNativeEditor() {
        if (!native_editor_) return;
        native_editor_ = false;
        if (hdr.drawCallback())
            hdr.drawCallback()(this, -1, gensym("lua_edit_close"), 0, nullptr);
    }

    // ---- keyboard & clipboard: native capture in PlugData (macOS, Windows), else #key / #keyname

    void startKeyCapture() {
        if (keymon_on_ || !isPlugDataBackend() || !gr_keymon::start(true)) return;
        keymon_on_ = true;
        clock_delay(key_clock_, 15.0);
    }

    void stopKeyCapture() {
        clock_unset(blur_clock_);
        if (!keymon_on_) return;
        keymon_on_ = false;
        gr_keymon::stop();
        clock_unset(key_clock_);
    }

    static void onKeyPoll(PxAgent* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->keymon_on_) return;
        int code;
        while (self->keymon_on_ && gr_keymon::pop(code)) self->handleCaptured(code);
        if (self->keymon_on_) clock_delay(self->key_clock_, 15.0);
    }

    // a key of gr_keymon in text mode: a character or a command
    void handleCaptured(int code) {
        if (!editing_) return;
        switch (code) {
            case 10: submitInline(); break;
            case 27: stopInlineEdit(false); break;
            case 8: backspaceChar(); break;
            case gr_keymon::ForwardDelete: deleteForwardChar(); break;
            case gr_keymon::Left: handleKeyName("Left"); break;
            case gr_keymon::Right: handleKeyName("Right"); break;
            case gr_keymon::Up: handleKeyName("Up"); break;
            case gr_keymon::Down: handleKeyName("Down"); break;
            case gr_keymon::Home: handleKeyName("Home"); break;
            case gr_keymon::End: handleKeyName("End"); break;
            case gr_keymon::Paste: insertText(readSystemClipboard()); break;
            case gr_keymon::SelectAll: selectAll(); break;
            case gr_keymon::ClearLine: clearLine(); break;
            case gr_keymon::Click:
                // the capture also sees clicks on this object: wait for mousePressed() to tell them apart
                click_time_ = sys_getrealtime();
                clock_delay(blur_clock_, 250.0);
                break;
            default:
                if (code >= 32) insertText(encodeUtf8Codepoint(static_cast<uint32_t>(code)));
        }
    }

    static void onBlurTick(PxAgent* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->editing_ && self->press_time_ < self->click_time_ - 0.3) self->stopInlineEdit(false);
    }

    bool duplicateKey(int route, int code) {
        const double now = clock_getlogicaltime();
        if (echo_route_ && echo_route_ != route && echo_code_ == code && echo_time_ == now) {
            echo_route_ = 0;
            return true;
        }
        echo_route_ = route;
        echo_code_ = code;
        echo_time_ = now;
        echo_used_ = false;
        return false;
    }

    static int nameToCode(const std::string& n) {
        if (n == "Return" || n == "Enter" || n == "KP_Enter") return 10;
        if (n == "Escape") return 27;
        if (n == "BackSpace") return 8;
        if (n == "Delete") return 127;
        if (n == "Space" || n == "space") return 32;
        if (n == "slash" || n == "KP_Divide") return '/';
        if (n == "period" || n == "KP_Decimal") return '.';
        if (n == "comma") return ',';
        if (n == "minus" || n == "KP_Subtract") return '-';
        if (n == "plus" || n == "KP_Add") return '+';
        if (n == "equal") return '=';
        if (n == "underscore") return '_';
        if (n == "colon") return ':';
        if (n == "semicolon") return ';';
        if (n == "question") return '?';
        if (n == "exclam") return '!';
        if (n == "quotedbl") return '"';
        if (n == "apostrophe") return '\'';
        if (n.size() == 1) return static_cast<unsigned char>(n[0]);
        if (n.size() == 4 && n.rfind("KP_", 0) == 0 && std::isdigit(static_cast<unsigned char>(n[3])))
            return static_cast<unsigned char>(n[3]);
        return 0;
    }

    static std::string encodeUtf8Codepoint(uint32_t cp) {
        std::string out;
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp <= 0x10FFFF) {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
        return out;
    }

    static std::string readSystemClipboard() {
#if defined(_WIN32)
        std::string out;
        if (!OpenClipboard(nullptr)) return out;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (const wchar_t* w = static_cast<const wchar_t*>(GlobalLock(h))) {
                const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
                if (n > 1) {
                    out.resize(static_cast<size_t>(n - 1));
                    WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], n, nullptr, nullptr);
                }
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
        for (char& c : out) if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        return out;
#else
#if defined(__APPLE__)
        // without a UTF-8 locale pbpaste writes accented letters in another encoding
        const char* cmd = "LC_ALL=en_US.UTF-8 /usr/bin/pbpaste 2>/dev/null";
#else
        // the time limit: the owner of the clipboard may be the program this call is blocking
        const char* cmd = "(timeout 1 wl-paste --no-newline 2>/dev/null || timeout 1 xclip -selection clipboard -o "
                          "2>/dev/null || timeout 1 xsel --clipboard --output 2>/dev/null)";
#endif
        std::string out;
        if (FILE* fp = popen(cmd, "r")) {
            char buf[512];
            while (out.size() < 4096 && std::fgets(buf, sizeof buf, fp)) out += buf;
            pclose(fp);
        }
        for (char& c : out) if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        return out;
#endif
    }

    void insertText(const std::string& s) {
        if (s.empty()) return;
        if (select_all_) {
            inline_text_.clear();
            cursor_ = 0;
            select_all_ = false;
        }
        cursor_ = std::min(cursor_, inline_text_.size());
        inline_text_.insert(cursor_, s);
        cursor_ += s.size();
        history_pos_ = -1;
        repaint(gramsci::LAYER_MAIN);
    }

    void backspaceChar() {
        if (select_all_) {
            inline_text_.clear();
            cursor_ = 0;
            select_all_ = false;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        cursor_ = std::min(cursor_, inline_text_.size());
        if (cursor_ == 0) return;
        const size_t prev = prevUtf8(inline_text_, cursor_);
        inline_text_.erase(prev, cursor_ - prev);
        cursor_ = prev;
        history_pos_ = -1;
        repaint(gramsci::LAYER_MAIN);
    }

    void deleteForwardChar() {
        if (select_all_) {
            inline_text_.clear();
            cursor_ = 0;
            select_all_ = false;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        cursor_ = std::min(cursor_, inline_text_.size());
        if (cursor_ >= inline_text_.size()) return;
        const size_t next = nextUtf8(inline_text_, cursor_);
        inline_text_.erase(cursor_, next - cursor_);
        history_pos_ = -1;
        repaint(gramsci::LAYER_MAIN);
    }

    void selectAll() {
        select_all_ = !inline_text_.empty();
        cursor_ = inline_text_.size();
        repaint(gramsci::LAYER_MAIN);
    }

    void clearLine() {
        inline_text_.clear();
        cursor_ = 0;
        select_all_ = false;
        history_pos_ = -1;
        repaint(gramsci::LAYER_MAIN);
    }

    // Control or Command with a letter (their state comes from #keyname)
    bool shortcut(int code) {
        if (code == 'v' || code == 'V' || code == 22) insertText(readSystemClipboard());
        else if (code == 'a' || code == 'A' || code == 1) selectAll();
        else if (code == 'u' || code == 'U' || code == 21 || code == 8 || code == 127) clearLine();
        else return false;
        return true;
    }

    bool handleKeyCode(int code) {
        if (!editing_) return false;
        if (ctrl_down_ && shortcut(code)) return true;
        if (code == 13 || code == 10) { submitInline(); return true; }
        if (code == 27) { stopInlineEdit(false); return true; }
        if (code == 8) { backspaceChar(); return true; }
        if (code == 127) {
#ifdef __APPLE__
            backspaceChar();   // the Delete key of Mac keyboards
#else
            deleteForwardChar();
#endif
            return true;
        }
        if ((code >= 32 && code <= 126) || (code >= 160 && code <= 0x10FFFF)) {
            insertText(encodeUtf8Codepoint(static_cast<uint32_t>(code)));
            return true;
        }
        return false;
    }

    void handleKeyName(const std::string& n) {
        if (!editing_) return;
        if (ctrl_down_ && n.size() == 1 && shortcut(static_cast<unsigned char>(n[0]))) return;
        if (ctrl_down_ && n == "BackSpace") { clearLine(); return; }
        if (n == "Return" || n == "Enter" || n == "KP_Enter") submitInline();
        else if (n == "Escape") stopInlineEdit(false);
        else if (n == "BackSpace") backspaceChar();
        else if (n == "Delete") deleteForwardChar();
        else if (n == "Left") { select_all_ = false; cursor_ = prevUtf8(inline_text_, cursor_); repaint(gramsci::LAYER_MAIN); }
        else if (n == "Right") { select_all_ = false; cursor_ = nextUtf8(inline_text_, cursor_); repaint(gramsci::LAYER_MAIN); }
        else if (n == "Home") { select_all_ = false; cursor_ = 0; repaint(gramsci::LAYER_MAIN); }
        else if (n == "End") { select_all_ = false; cursor_ = inline_text_.size(); repaint(gramsci::LAYER_MAIN); }
        else if (n == "Up") stepHistory(-1);
        else if (n == "Down") stepHistory(+1);
        else if (const int code = nameToCode(n)) {
            if (code >= 32 && code <= 126) insertText(std::string(1, static_cast<char>(code)));
        } else if (n.size() >= 2 && (static_cast<unsigned char>(n[0]) & 0x80) != 0) {
            // multi-byte UTF-8 character name (accented letters)
            insertText(n);
        }
    }

    // ------------------------------------------------------------------ messages

    void onBang(int) { showWindow(); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;
        if (sel == "chat" || sel == "show") showWindow();
        else if (sel == "prompt") input(gramsci::atomsToText(argc, argv));
        else if (sel == "preferences" || sel == "settings") openPreferences();
        else if (sel == "new" || sel == "undo" || sel == "apply" || sel == "discard" || sel == "stop")
            input("/" + sel);
        else if (sel == "fix") {
            const std::string rest = gramsci::atomsToText(argc, argv);
            input(rest.empty() ? "/fix" : "/fix " + rest);
        } else if (sel == "explain" || sel == "teachme") {
            const std::string rest = gramsci::atomsToText(argc, argv);
            input(rest.empty() ? "/explain" : "/explain " + rest);
        } else if (sel == "edit") {
            if (!inline_mode_) setInlineMode(true);
            if (native_editor_) closeNativeEditor();
            if (argc > 0) {
                inline_text_ = gramsci::atomsToText(argc, argv);
                cursor_ = inline_text_.size();
            }
            startInlineEdit();
            syncTkEntryText();
        } else if (sel == "text") {
            inline_text_ = gramsci::atomsToText(argc, argv);
            cursor_ = inline_text_.size();
            select_all_ = false;
            syncTkEntryText();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "submit") {
            submitInline();
        } else if (sel == "cancel") {
            stopInlineEdit(false);
        } else if (sel == "_inline") {
            handleTkInlineMsg(argc, argv);
        } else if (sel == "textedited") {
            native_editor_ = false;
            if (!editing_) return;
            const std::string text = argc >= 1 ? gramsci::AtomValue::fromAtom(argv[0]).raw : "";
            const int how = argc >= 2 && argv[1].a_type == A_FLOAT ? static_cast<int>(atom_getfloat(&argv[1])) : 0;
            if (how == 1 || how == 2) {   // Return, or the field lost the focus: only Return sends
                inline_text_ = text;
                cursor_ = inline_text_.size();
            }
            if (how == 1) submitInline();
            else stopInlineEdit(false);
        }
        else if (sel == "open") openOffer();
        else if (sel == "later") clearOffer();
        else setParam(sel, argc, argv);
    }

    void handleTkInlineMsg(int argc, t_atom* argv) {
        if (argc < 1) return;
        const std::string op = gramsci::AtomValue::fromAtom(argv[0]).raw;
        if (argc >= 2) {
            inline_text_ = gramsci::filedrop::decodeHex(argc - 1, argv + 1);
            for (char& c : inline_text_) if (c == '\r' || c == '\n' || c == '\t') c = ' ';
            cursor_ = inline_text_.size();
        }
        if (op == "submit") {
            tk_entry_active_ = false;
            if (!isPlugDataBackend() && canvas() && glist_isvisible(canvas())) {
                t_canvas* cnv = glist_getcanvas(canvas());
                pdgui_vmess("gramsci_agent_close", "crr", cnv, bindName(), objectTag());
            }
            submitInline();
        } else if (op == "cancel") {
            stopInlineEdit(false);
        } else if (op == "blur") {
            stopInlineEdit(false);
        } else if (op == "up") {
            stepHistory(-1);
        } else if (op == "down") {
            stepHistory(+1);
        }
    }

    // the inline view has the prompt field; the window view is compact
    void setInlineMode(bool on) {
        if (on == inline_mode_) return;
        if (popup_ != PopupKind::None) closePopup();
        inline_mode_ = on;
        if (!on) {
            stopInlineEdit(false);
            if (std::abs(base_h_ - kInlineH) < 1.0f) base_h_ = kCompactH;
        } else if (base_h_ < 132.0f) {
            base_h_ = kInlineH;
        }
        sizeTo(base_w_, base_h_);
        repaint(gramsci::LAYER_ALL);
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        std::string v = gramsci::atomsToText(argc, argv);
        if (sel == "view") {   // a name, or the index of the properties menu
            setInlineMode(gramsci::choiceIndex(argc, argv, {"inline", "window"}, inline_mode_ ? 0 : 1) == 0);
            return true;
        } else if (sel == "inline") {
            const bool on = argc == 0 || (argv[0].a_type == A_FLOAT ? atom_getfloat(&argv[0]) != 0.0f : (v != "0" && v != "false"));
            setInlineMode(on);
            return true;
        } else if (sel == "nativeeditor") {
            const bool on = argc == 0 || (argv[0].a_type == A_FLOAT ? atom_getfloat(&argv[0]) != 0.0f : (v != "0" && v != "false"));
            if (on != native_opt_) {
                stopInlineEdit(false);
                native_opt_ = on;
            }
        } else if (sel == "mode") {
            const std::string m = gramsci::choiceIndex(argc, argv, {"native", "python"}, mode_ == "python") ? "python" : "native";
            if (m != mode_) {
                stopHost();   // started again on the next use
                mode_ = m;
            }
        } else if (sel == "backend" || sel == "agent") {
            if (argc == 1 && argv[0].a_type == A_FLOAT) {   // from the properties menu
                const int i = std::clamp(static_cast<int>(argv[0].a_w.w_float), 0, kBackends - 1);
                // a server of config.json is shown as "default": confirming the panel keeps it
                if (i == 0 && !backend_.empty() && backendIndex(backend_) == 0) return true;
                v = i ? backendName(i) : "";
            }
            if (v == "default") v.clear();
            if (v == backend_ && (v.empty() || shown_backend_.empty() || v == shown_backend_)) return true;
            backend_ = v;
            model_.clear();
            shown_backend_.clear();
            shown_model_.clear();
            shown_place_.clear();
            closePopup();
            if (!v.empty()) send({"set", "backend", v});
        } else if (sel == "model") {
            if (v == "default") v.clear();
            if (v == model_ && v == shown_model_) return true;
            model_ = v;
            shown_model_ = v;
            closePopup();
            send({"set", "model", v.empty() ? "default" : v});
        } else if (sel == "target") {
            if (argc == 1 && argv[0].a_type == A_FLOAT) {
                static const char* names[] = {"", "auto", "subpatch", "abstraction"};
                v = names[std::clamp(static_cast<int>(argv[0].a_w.w_float), 0, 3)];
            }
            if (v == "default") v.clear();
            if (v == target_) return true;
            target_ = v;
            if (!v.empty()) send({"set", "target", v});
        } else if (sel == "workbench") {
            if (argc == 1 && argv[0].a_type == A_FLOAT)   // the properties menu: inherit, on, off
                v = switchName(std::clamp(static_cast<int>(argv[0].a_w.w_float), 0, 2));
            v = switchValue(v);
            if (v == workbench_) return true;
            workbench_ = v;
            if (!v.empty()) send({"set", "workbench", v});
        } else if (sel == "libs") {
            if (argc == 1 && argv[0].a_type == A_FLOAT) v = libsName(std::clamp(static_cast<int>(argv[0].a_w.w_float), 0, 4));
            v = libsValue(v);
            if (v == libs_) return true;
            libs_ = v;
            if (!v.empty()) send({"set", "libs", v});
        } else if (sel == "lang") {
            if (v == lang_) return true;
            lang_ = v;
            send({"set", "lang", v});
        } else if (sel == "python") {
            python_ = v;
        } else {
            return false;
        }
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    // ------------------------------------------------------------------ properties

    // the choices of the properties menu (other servers of config.json are named by message)
    static constexpr int kBackends = 12;
    static const char* backendName(int i) {
        static const char* names[kBackends] = {"", "claude", "opencode", "agy", "codex", "ollama", "api",
                                               "openrouter", "lmstudio", "llamacpp", "strata", "command"};
        return names[i];
    }
    static int backendIndex(const std::string& v) {
        for (int i = 1; i < kBackends; ++i)
            if (v == backendName(i) || (v == "openai" && std::string(backendName(i)) == "api")) return i;
        return 0;
    }

    static const char* switchName(int i) {
        static const char* names[] = {"", "on", "off"};
        return names[i];
    }
    // "on", "off" or empty for the setting of config.json
    static std::string switchValue(const std::string& v) {
        if (v == "on" || v == "1") return "on";
        if (v == "off" || v == "0") return "off";
        return "";
    }

    // the choices of the "Libraries" menu: what is saved, empty for the setting of config.json
    static const char* libsName(int i) {
        static const char* names[] = {"", "vanilla", "gramsci", "else", "default"};
        return names[i];
    }
    static std::string libsValue(std::string v) {
        if (v == "inherit") return "";
        std::replace(v.begin(), v.end(), ' ', '+');
        return v == "gramsci+else" || v == "else+gramsci" ? "default" : v;
    }

    static int indexOf(const std::string& v, std::initializer_list<const char*> names) {
        int i = 0;
        for (const char* n : names) {
            if (v == n) return i;
            ++i;
        }
        return 0;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addCombo("View", "view", inline_mode_ ? 0 : 1, {"inline", "window"});
        b.addCombo("Helper", "mode", mode_ == "python", {"native", "python"});
        std::vector<const char*> ais{"default"};
        for (int i = 1; i < kBackends; ++i) ais.push_back(backendName(i));
        b.addCombo("AI", "backend", backendIndex(backend_), ais);
        b.addText("Model", "model", model_.empty() ? "default" : model_.c_str());
        b.addCombo("Create", "target", indexOf(target_, {"", "auto", "subpatch", "abstraction"}),
                   {"default", "auto", "subpatch", "abstraction"});
        b.addCombo("Libraries", "libs", indexOf(libs_, {"", "vanilla", "gramsci", "else", "default"}),
                   {"inherit", "vanilla", "gramsci", "else", "gramsci+else"});
        b.addCombo("Workbench", "workbench", indexOf(workbench_, {"", "on", "off"}), {"inherit", "on", "off"});
        b.addText("Language", "lang", lang_.empty() ? "auto" : lang_.c_str());
        b.addText("Python program", "python", python_.c_str());
        b.addBool("plugdata native text field", "nativeeditor", native_opt_);
        b.section("Appearance");
        themeProperty(b);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        const std::string sel = method;
        // the dialog sends "default"/"auto" for empty fields
        if (sel == "lang" && gramsci::atomsToText(argc, argv) == "auto" && lang_.empty()) return;
        if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ helper process

#if defined(_WIN32)
    static constexpr const char* kHostName = "gr_agent_host.exe";
#elif defined(__linux__) && defined(__x86_64__)
    static constexpr const char* kHostName = "gr_agent_host.l_amd64";
#elif defined(__linux__)
    static constexpr const char* kHostName = "gr_agent_host.l_arm64";
#else
    static constexpr const char* kHostName = "gr_agent_host";
#endif

    void fail(const std::string& why) {
        pd_error(this, "gr.agent: %s", why.c_str());
        appendLog("error", why);
        setStatus("error", why);
    }

    bool ensureHost() {
        if (host_.running()) return true;
        if (!canvas()) return false;
        const std::string dir = gragent::moduleDir(reinterpret_cast<const void*>(&PxAgent::onTick)), res = dir + "/gr_agent";
        std::vector<std::string> args;
        if (mode_ == "python") {
            const char* env = std::getenv("GR_AGENT_PYTHON");
            const std::string python = !python_.empty() ? python_ : env && *env ? std::string(env) : gragent::findPython();
            if (python.empty()) { fail("Python 3 not found: set the property or @python <path>"); return false; }
            args = {python, res + "/gr_agent_host.py", "--dir", res};
        } else {
            const std::string host = dir + "/" + kHostName;
            if (!gragent::canRun(host)) {
                fail("no native helper (" + host + "): try the message mode python");
                return false;
            }
            args = {host, "--dir", res};
        }
        std::string error;
        if (!host_.start(args, error)) {
            fail("cannot start " + args[0] + ": " + error);
            return false;
        }
        in_.clear();
        out_.clear();
        send({"hello", canvas_getdir(canvas())->s_name, canvas_getrootfor(canvas())->gl_name->s_name,
              isPlugDataBackend() ? "plugdata" : "pd", installedLibraries()});
        if (!backend_.empty()) send({"set", "backend", backend_});
        if (!model_.empty()) send({"set", "model", model_});
        if (!target_.empty()) send({"set", "target", target_});
        if (!libs_.empty()) send({"set", "libs", libs_});
        if (!workbench_.empty()) send({"set", "workbench", workbench_});
        if (!lang_.empty()) send({"set", "lang", lang_});
        sendTheme();
        clock_delay(clock_, 20.0);
        return true;
    }

    void stopHost() {
        if (clock_) clock_unset(clock_);
        if (host_.running()) {
            send({"quit"});
            flush();
            host_.stop();
        }
        models_loading_ = false;
        pending_models_fetch_ = false;
        if (state_ == "busy") {
            state_ = "idle";
            status_.clear();
        }
        updateSpinner();
    }

    void send(const std::vector<std::string>& fields) {
        if (!host_.running()) return;
        out_ += gragent::encodeLine(fields);
        flush();
    }

    void flush() {
        while (!out_.empty()) {
            const size_t n = host_.write(out_.data(), out_.size());
            if (n == 0) break;
            out_.erase(0, n);
        }
    }

    static void onTick(PxAgent* x) { x->tick(); }

    void tick() {
        if (!host_.running()) return;
        flush();
        const bool closed = !host_.read(in_);
        size_t nl;
        while (host_.running() && (nl = in_.find('\n')) != std::string::npos) {
            const auto fields = gragent::decodeLine(in_.substr(0, nl));
            in_.erase(0, nl + 1);
            handle(fields);
        }
        if (closed) {
            stopHost();
            fail("the helper quit (see the Pure Data console)");
            return;
        }
        if (host_.running()) clock_delay(clock_, 40.0);
    }

    void showWindow() {
        if (!ensureHost()) return;
        host_.allowForeground();
        send({"show"});
    }

    void input(const std::string& text) {
        if (!text.empty() && ensureHost()) send({"input", text});
    }

    // the settings, in the window
    void openPreferences() {
        if (!ensureHost()) return;
        host_.allowForeground();
        send({"preferences"});
        clock_delay(clock_, 20.0);
    }

    // ------------------------------------------------------------------ messages of the helper

    void setStatus(const std::string& state, const std::string& text) {
        {
            gramsci::StateLock lk(stateMutex());
            state_ = state;
            status_ = text;
            updateSpinner();
        }
        repaint(gramsci::LAYER_MAIN);
        t_atom a[2];
        SETSYMBOL(&a[0], gensym(state.c_str()));
        SETSYMBOL(&a[1], gensym(printable(text).c_str()));
        outletAnything(0, gensym("status"), 2, a);
    }

    // Pd's atom_string, used by [print], writes one byte past its buffer and aborts Pd when a long
    // symbol has a character to be escaped exactly at the limit: a line break moves it away
    static std::string printable(std::string s) {
        size_t written = 0;
        for (size_t i = 0; i + 1 < s.size() && written < MAXPDSTRING - 2; ++i) {
            const char c = s[i];
            const bool escaped = c == ';' || c == ',' || c == '\\' || c == ' ' ||
                                 (c == '$' && isdigit(static_cast<unsigned char>(s[i + 1])));
            if (escaped && written == MAXPDSTRING - 3) {
                s.insert(i, 1, '\n');
                break;
            }
            written += escaped ? 2 : 1;
        }
        return s;
    }

    void outletWords(const char* selector, const std::vector<std::string>& words) {
        std::vector<t_atom> a(words.size());
        for (size_t i = 0; i < words.size(); ++i) SETSYMBOL(&a[i], gensym(printable(words[i]).c_str()));
        outletAnything(0, gensym(selector), static_cast<int>(a.size()), a.data());
    }

    void handle(const std::vector<std::string>& f) {
        const std::string& what = f[0];
        auto arg = [&](size_t i) { return i < f.size() ? f[i] : std::string(); };
        if (what == "settings") {
            const bool chosen = arg(5) == "1";
            if (chosen) beginEdit();
            bool fetchAfter = false;
            bool rebuild = false;
            {
                gramsci::StateLock lk(stateMutex());
                shown_backend_ = arg(1);
                shown_model_ = arg(2);
                shown_place_ = arg(6);
                if (chosen) {
                    backend_ = arg(1);
                    model_ = arg(2);
                    target_ = arg(3);
                    lang_ = arg(4) == "auto" ? "" : arg(4);
                    if (!arg(7).empty()) libs_ = arg(7);
                    if (!arg(8).empty()) workbench_ = switchValue(arg(8));
                }
                if (pending_models_fetch_) {
                    pending_models_fetch_ = false;
                    if (popup_ == PopupKind::Model && isDynamicBackend(shown_backend_) &&
                        models_cache_.find(shown_backend_) == models_cache_.end()) {
                        models_loading_ = true;
                        fetchAfter = true;
                    }
                }
                if (popup_ != PopupKind::None) {
                    buildPopupItems();
                    rebuild = true;
                }
            }
            if (fetchAfter) send({"models"});
            if (rebuild) {
                gramsci::StateLock lk(stateMutex());
                applyPopupSize();
            } else {
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (what == "backends") {
            gramsci::StateLock lk(stateMutex());
            backends_.clear();
            for (size_t i = 1; i < f.size(); ++i)
                if (!f[i].empty()) backends_.push_back(f[i]);
            if (popup_ == PopupKind::Agent) {
                buildPopupItems();
                applyPopupSize();
            }
        } else if (what == "models") {
            const std::string backend = arg(1);
            const bool ok = arg(2) == "1";
            std::vector<std::string> list;
            for (size_t i = 3; i < f.size(); ++i)
                if (!f[i].empty()) list.push_back(f[i]);
            gramsci::StateLock lk(stateMutex());
            if (ok) {
                models_cache_[backend] = std::move(list);
                models_failed_.erase(backend);
            } else {
                models_failed_.insert(backend);
            }
            if (backend == activeBackend()) models_loading_ = false;
            if (popup_ == PopupKind::Model) {
                buildPopupItems();
                applyPopupSize();
            }
        } else if (what == "log") {
            if (arg(1) == "clear") clearLog();
            else appendLog(arg(1), arg(2));
        } else if (what == "status") {
            if (arg(1) == "busy") clearOffer();
            setStatus(arg(1), arg(2));
        } else if (what == "reply") {
            outletWords("reply", {arg(1)});
        } else if (what == "held") {   // held MODE COUNT
            {
                gramsci::StateLock lk(stateMutex());
                held_mode_ = arg(1);
                held_count_ = std::atoi(arg(2).c_str());
            }
            repaint(gramsci::LAYER_MAIN);
            t_atom a[2];
            SETSYMBOL(&a[0], gensym(held_mode_.empty() ? "none" : held_mode_.c_str()));
            SETFLOAT(&a[1], static_cast<float>(held_count_));
            outletAnything(0, gensym("permission"), 2, a);
        } else if (what == "offer") {
            {
                gramsci::StateLock lk(stateMutex());
                offer_kind_ = arg(1);
                offer_name_ = arg(2);
            }
            repaint(gramsci::LAYER_MAIN);
            outletWords("created", {arg(1), arg(2)});
        } else if (what == "open") {
            open(arg(1), arg(2));
        } else if (what == "query") {
            std::string content;
            const auto boxes = find(arg(2), arg(3));
            if (!boxes.empty() && arg(2) == "subpatch") content = savedText(boxes.back());
            send({"state", arg(1), boxes.empty() ? "0" : "1", content});
        } else if (what == "remove") {
            for (t_gobj* y : find(arg(2), arg(3))) glist_delete(canvas(), y);
            waiting_.erase(arg(3));
            canvas_dirty(canvas(), 1);
            redrawPatch();
            clearOffer();
            send({"applied", arg(1), "1", arg(3), ""});
            outletWords("removed", {arg(3)});
        } else if (what == "describe") {   // describe REQ SCOPE NAME
            std::string text, error;
            const bool ok = describe(arg(2), arg(3), text, error);
            send({"description", arg(1), ok ? "1" : "0", text, error});
        } else if (what == "annotate") {   // annotate REQ SCOPE NAME FILE
            std::string error;
            const int n = annotate(arg(2), arg(3), arg(4), error);
            send({"annotated", arg(1), n >= 0 ? "1" : "0", std::to_string(std::max(0, n)), error});
        } else if (what == "fix") {   // fix REQ SCOPE NAME FILE
            std::string error, added;
            const bool ok = applyFix(arg(2), arg(3), arg(4), added, error);
            send({"fixed", arg(1), ok ? "1" : "0", error, added});
        } else if (what == "mark") {  // mark REQ TOKEN 0|1
            const auto found = findBalloon(canvas(), arg(2), 0);
            if (found.first) {
                t_atom a;
                SETFLOAT(&a, arg(3) == "1" ? 1.0f : 0.0f);
                pd_typedmess(&found.first->g_pd, gensym("fixed"), 1, &a);
                canvas_dirty(found.second, 1);
                if (gramsci::filedrop::PlugDataDropWatcher::supported())
                    gramsci::filedrop::PlugDataDropWatcher::redraw(found.second);
            }
            send({"marked", arg(1), found.first ? "1" : "0"});
        } else if (what == "unannotate") {
            send({"annotated", arg(1), "1", std::to_string(removeBalloons(canvas(), 0)), ""});
        } else if (what == "apply") {
            // apply REQ KIND NAME FILE OLDKIND OLDNAME CONNECTIONS [ABSDIR]
            std::string name = arg(3), errors;
            const bool ok = apply(arg(2), name, arg(4), arg(5), arg(6), arg(8), arg(9), errors);
            send({"applied", arg(1), ok ? "1" : "0", name, errors});
        }
    }

    // ------------------------------------------------------------------ the patch

    static bool isCanvas(t_gobj* y) { return std::string(class_getname(pd_class(&y->g_pd))) == "canvas"; }

    // the boxes of this patch that are the subpatch or the abstraction `name`
    std::vector<t_gobj*> find(const std::string& kind, const std::string& name) {
        std::vector<t_gobj*> found;
        if (!canvas() || name.empty()) return found;
        for (t_gobj* y = canvas()->gl_list; y; y = y->g_next) {
            t_object* ob = pd_checkobject(&y->g_pd);
            if (!ob || ob == reinterpret_cast<t_object*>(this)) continue;
            if (kind == "subpatch") {
                if (!isCanvas(y)) continue;
                t_canvas* c = reinterpret_cast<t_canvas*>(y);
                if (!canvas_isabstraction(c) && name == c->gl_name->s_name) found.push_back(y);
            } else {
                const t_binbuf* b = ob->te_binbuf;
                if (ob->te_type == T_OBJECT && b && binbuf_getnatom(b) > 0 &&
                    atom_getsymbol(binbuf_getvec(b)) == gensym(name.c_str()))
                    found.push_back(y);
            }
        }
        return found;
    }

    static std::string savedText(t_gobj* y) {
        t_binbuf* b = binbuf_new();
        gobj_save(y, b);
        char* text = nullptr;
        int length = 0;
        binbuf_gettext(b, &text, &length);
        std::string out(text, static_cast<size_t>(length));
        freebytes(text, static_cast<size_t>(length));
        binbuf_free(b);
        if (!out.empty() && out.back() != '\n') out += '\n';
        return out;
    }

    // Evaluates patch file messages into `cnv`, as pasting does
    static void evalInto(t_canvas* cnv, t_binbuf* b) {
        const int dsp = canvas_suspend_dsp();
        t_symbol *x = gensym("#X"), *n = gensym("#N"), *a = gensym("#A");
        t_pd *boundx = x->s_thing, *boundn = n->s_thing, *bounda = a->s_thing;
        a->s_thing = nullptr;
        x->s_thing = &cnv->gl_pd;
        n->s_thing = &pd_canvasmaker;
        binbuf_eval(b, nullptr, 0, nullptr);
        // close anything the text left open
        for (int i = 0; i < 16 && x->s_thing && x->s_thing != &cnv->gl_pd; ++i)
            pd_vmess(x->s_thing, gensym("pop"), "i", 0);
        a->s_thing = bounda;
        x->s_thing = boundx;
        n->s_thing = boundn;
        canvas_resume_dsp(dsp);
    }

    static int countBoxes(t_canvas* c) {
        int n = 0;
        for (t_gobj* y = c->gl_list; y; y = y->g_next) ++n;
        return n;
    }

    static t_gobj* boxAt(t_canvas* c, int index) {
        t_gobj* y = c->gl_list;
        while (y && index-- > 0) y = y->g_next;
        return y;
    }

    // A free spot just to the right of this object (where it is seen without scrolling); further boxes
    // go below the earlier ones
    void spot(int& x, int& y) {
        t_object* me = reinterpret_cast<t_object*>(this);
        x = me->te_xpix + static_cast<int>(std::round(base_w_)) + 16;
        y = me->te_ypix;
        for (int tries = 0; tries < 200; ++tries) {
            bool taken = false;
            for (t_gobj* o = canvas()->gl_list; o; o = o->g_next) {
                t_object* ob = pd_checkobject(&o->g_pd);
                // boxes that start in the column (their width is not known without a window)
                if (ob && ob != me && ob->te_xpix > x - 40 && ob->te_xpix < x + 120 && std::abs(ob->te_ypix - y) < 26)
                    taken = true;
            }
            if (!taken) break;
            y += 30;
        }
    }

    // The patch file written by the helper: what each canvas should contain
    struct Plan {
        struct Wire { int from, outlet, to, inlet; };
        std::vector<std::string> boxes;
        std::vector<Wire> wires;
        std::map<int, Plan> children;   // subpatches by box index
    };

    static void readPlan(std::istringstream& lines, Plan& plan) {
        std::string line;
        while (std::getline(lines, line)) {
            std::istringstream in(line);
            std::string head, what;
            in >> head >> what;
            if (head == "#N") {
                Plan child;
                readPlan(lines, child);   // returns after its "restore" line
                plan.children[static_cast<int>(plan.boxes.size())] = std::move(child);
                plan.boxes.push_back("pd");
            } else if (what == "restore") {
                return;
            } else if (what == "connect") {
                Plan::Wire w{};
                char semi;
                if (in >> w.from >> w.outlet >> w.to >> w.inlet >> semi) plan.wires.push_back(w);
            } else if (what == "obj" || what == "msg" || what == "text" || what == "floatatom" || what == "symbolatom") {
                int x, y;
                in >> x >> y;
                std::string rest;
                std::getline(in, rest);
                while (!rest.empty() && (rest.front() == ' ')) rest.erase(rest.begin());
                if (!rest.empty() && rest.back() == ';') rest.pop_back();
                plan.boxes.push_back(what == "obj" ? rest : what);
            }
        }
    }

    // Objects Pd could not create and connections it refused
    // `own`: folders of the abstractions made by gr.agent or by the user, whose contents are checked too
    static void inspect(t_canvas* c, const Plan* plan, const std::string& where, std::vector<std::string>& errors, int depth,
                        const std::vector<std::string>& own) {
        int index = 0;
        for (t_gobj* y = c->gl_list; y; y = y->g_next, ++index) {
            t_object* ob = pd_checkobject(&y->g_pd);
            if (!ob) continue;
            if (ob->te_type == T_OBJECT && std::string(class_getname(pd_class(&y->g_pd))) == "text") {
                char* text = nullptr;
                int length = 0;
                binbuf_gettext(ob->te_binbuf, &text, &length);
                errors.push_back("couldn't create [" + std::string(text, static_cast<size_t>(length)) + "]" + where);
                freebytes(text, static_cast<size_t>(length));
            } else if (isCanvas(y) && !canvas_isabstraction(reinterpret_cast<t_canvas*>(y)) && depth < 8) {
                const Plan* child = nullptr;
                if (plan) {
                    const auto it = plan->children.find(index);
                    if (it != plan->children.end()) child = &it->second;
                }
                t_canvas* sub = reinterpret_cast<t_canvas*>(y);
                inspect(sub, child, " in [pd " + std::string(sub->gl_name->s_name) + "]", errors, depth + 1, own);
            } else if (isCanvas(y) && depth < 8) {   // an abstraction, inside a workbench
                t_canvas* sub = reinterpret_cast<t_canvas*>(y);
                const std::string folder = canvas_getdir(sub)->s_name, file = sub->gl_name->s_name;
                if (depth > 1 || std::find(own.begin(), own.end(), folder) == own.end()) continue;
                std::ifstream in(gragent::nativePath(folder + "/" + file), std::ios::binary);
                std::ostringstream content;
                content << in.rdbuf();
                std::istringstream lines(content.str());
                std::string header;
                std::getline(lines, header);
                Plan inside;
                readPlan(lines, inside);
                inspect(sub, &inside, " in [" + file + "]", errors, depth + 1, {});
            }
        }
        if (!plan) return;
        for (const auto& w : plan->wires) {
            gramsci::Connections wires(c);
            bool found = false;
            while (const t_linetraverser* t = found ? nullptr : wires.next())
                found = t->tr_outno == w.outlet && t->tr_inno == w.inlet &&
                        canvas_getindex(c, &t->tr_ob->ob_g) == w.from && canvas_getindex(c, &t->tr_ob2->ob_g) == w.to;
            if (found) continue;
            auto name = [&](int i) { return i >= 0 && i < static_cast<int>(plan->boxes.size()) ? plan->boxes[static_cast<size_t>(i)] : "?"; };
            errors.push_back("connection refused: [" + name(w.from) + "] outlet " + std::to_string(w.outlet) + " -> [" +
                             name(w.to) + "] inlet " + std::to_string(w.inlet) + where);
        }
    }

    bool subpatchNameTaken(const std::string& name) { return !find("subpatch", name).empty(); }

    // Creates one box from the file of the helper; returns it. `typed`: the atoms of the box being
    // replaced (an instance of the same abstraction keeps its creation arguments)
    t_gobj* create(const std::string& kind, std::string& name, const std::string& text, int px, int py,
                   const t_binbuf* typed) {
        t_binbuf* b = binbuf_new();
        if (kind == "subpatch") {
            binbuf_text(b, text.c_str(), text.size());
            t_atom* v = binbuf_getvec(b);
            const int n = binbuf_getnatom(b);
            int restore = -1;
            for (int i = n - 1; i >= 0; --i)
                if (v[i].a_type == A_SYMBOL && std::string(v[i].a_w.w_symbol->s_name) == "restore") { restore = i; break; }
            // #N canvas x y w h name vis ... #X restore x y pd name
            if (n < 8 || restore < 0 || restore + 4 >= n) { binbuf_free(b); return nullptr; }
            const std::string wanted = name;
            for (int k = 2; subpatchNameTaken(name); ++k) {
                const bool signal = !wanted.empty() && wanted.back() == '~';
                name = (signal ? wanted.substr(0, wanted.size() - 1) : wanted) + "-" + std::to_string(k) + (signal ? "~" : "");
            }
            SETSYMBOL(&v[6], gensym(name.c_str()));
            SETFLOAT(&v[7], 0);   // do not open its window
            SETFLOAT(&v[restore + 1], static_cast<float>(px));
            SETFLOAT(&v[restore + 2], static_cast<float>(py));
            SETSYMBOL(&v[restore + 4], gensym(name.c_str()));
        } else if (typed) {
            binbuf_addv(b, "ssii", gensym("#X"), gensym("obj"), px, py);
            binbuf_addbinbuf(b, typed);   // keeps $ arguments as typed
            binbuf_addsemi(b);
        } else {
            binbuf_addv(b, "ssiis;", gensym("#X"), gensym("obj"), px, py, gensym(name.c_str()));
        }
        const int before = countBoxes(canvas());
        evalInto(canvas(), b);
        binbuf_free(b);
        t_gobj* made = boxAt(canvas(), before);
        if (made && isCanvas(made)) canvas_loadbang(reinterpret_cast<t_canvas*>(made));
        return made;
    }

    // whether a [declare] of the canvas has "flag value"
    static bool hasDeclare(t_canvas* c, const std::string& flag, const std::string& value) {
        if (!c || value.empty()) return false;
        for (t_gobj* y = c->gl_list; y; y = y->g_next) {
            t_object* ob = pd_checkobject(&y->g_pd);
            if (!ob || ob->te_type != T_OBJECT || !ob->te_binbuf) continue;
            const int n = binbuf_getnatom(ob->te_binbuf);
            const t_atom* v = binbuf_getvec(ob->te_binbuf);
            if (n < 3 || v[0].a_type != A_SYMBOL || std::string(v[0].a_w.w_symbol->s_name) != "declare") continue;
            for (int i = 1; i + 1 < n; ++i) {
                if (v[i].a_type == A_SYMBOL && v[i].a_w.w_symbol->s_name == flag &&
                    v[i + 1].a_type == A_SYMBOL && v[i + 1].a_w.w_symbol->s_name == value)
                    return true;
            }
        }
        return false;
    }

    // Declares in the root patch what is not declared yet, with a [declare] box that keeps it
    void ensureDeclare(const std::vector<std::pair<std::string, std::string>>& wanted) {
        if (!canvas() || wanted.empty()) return;
        t_canvas* root = canvas_getrootfor(canvas());
        if (!root) root = canvas();
        std::vector<t_atom> missing;
        for (const auto& w : wanted) {
            if (hasDeclare(root, w.first, w.second)) continue;
            t_atom a;
            SETSYMBOL(&a, gensym(w.first.c_str()));
            missing.push_back(a);
            SETSYMBOL(&a, gensym(w.second.c_str()));
            missing.push_back(a);
        }
        if (!missing.empty()) {
            t_object* me = reinterpret_cast<t_object*>(this);
            int px = 20, py = 20;
            if (root == canvas()) {
                px = me->te_xpix;
                py = std::max(10, me->te_ypix - 28);
            }
            t_binbuf* b = binbuf_new();
            binbuf_addv(b, "ssiis", gensym("#X"), gensym("obj"), px, py, gensym("declare"));
            binbuf_add(b, static_cast<int>(missing.size()), missing.data());
            binbuf_addsemi(b);
            evalInto(root, b);
            binbuf_free(b);
            canvas_dirty(root, 1);
            if (gramsci::filedrop::PlugDataDropWatcher::supported())
                gramsci::filedrop::PlugDataDropWatcher::redraw(root);
        }
        std::vector<t_atom> all;
        for (const auto& w : wanted) {
            t_atom a;
            SETSYMBOL(&a, gensym(w.first.c_str()));
            all.push_back(a);
            SETSYMBOL(&a, gensym(w.second.c_str()));
            all.push_back(a);
        }
        pd_typedmess(&root->gl_pd, gensym("declare"), static_cast<int>(all.size()), all.data());
    }

    // whether Pd finds this file from the patch; `folder` receives where
    bool findsFile(const char* name, const char* extension, std::string* folder = nullptr) {
        if (!canvas()) return false;
        char dir[MAXPDSTRING], *base = nullptr;
        const int fd = canvas_open(canvas(), name, extension, dir, &base, MAXPDSTRING, 0);
        if (fd < 0) return false;
        sys_close(fd);
        if (folder) *folder = dir;
        return true;
    }

    // the libraries of the catalog that a patch made here could use
    std::string installedLibraries() {
        const bool bundled = isPlugDataBackend();   // PlugData comes with ELSE
        return bundled || findsFile("else/else-meta", ".pd") || findsFile("else-meta", ".pd") ? "gramsci else" : "gramsci";
    }

    // before creating boxes of a library: make the patch find it
    void declareLibraries(const std::string& libraries) {
        std::vector<std::pair<std::string, std::string>> wanted;
        std::istringstream words(libraries);
        std::string library;
        while (words >> library) {
            if (library == "else" && !isPlugDataBackend()) {
                wanted.push_back({"-path", "else"});
                wanted.push_back({"-lib", "else"});
            } else if (library == "gramsci" && !findsFile("gr.text-help", ".pd")) {
                wanted.push_back({"-path", gragent::moduleDir(reinterpret_cast<const void*>(&PxAgent::onTick))});
            }
        }
        ensureDeclare(wanted);
        // "-path else" is found in Pd's standard folders; elsewhere (a folder of the search path) the
        // full path is needed
        std::string folder;
        if (!wanted.empty() && std::string(" " + libraries + " ").find(" else ") != std::string::npos && !isPlugDataBackend() &&
            !findsFile("else-meta", ".pd") && findsFile("else/else-meta", ".pd", &folder))
            ensureDeclare({{"-path", folder}});
    }

    bool apply(const std::string& kind, std::string& name, const std::string& file, const std::string& oldKind,
               const std::string& oldName, const std::string& absDir, const std::string& libraries, std::string& errorText) {
        if (!canvas()) return false;
        std::ifstream f(gragent::nativePath(file), std::ios::binary);
        if (!f) { errorText = "cannot read " + file; return false; }
        std::ostringstream content;
        content << f.rdbuf();
        const std::string text = content.str();
        beginEdit();
        if (!absDir.empty()) ensureDeclare({{"-path", absDir}});
        declareLibraries(libraries);

        // take the old boxes away, remembering their places and connections
        struct Old { int x, y; std::vector<ParentLink> links; std::shared_ptr<t_binbuf> typed; };
        std::vector<Old> olds;
        if (!oldName.empty()) {
            for (t_gobj* y : find(oldKind, oldName)) {
                t_object* ob = pd_checkobject(&y->g_pd);
                Old old{ob->te_xpix, ob->te_ypix, {}, nullptr};
                if (kind == "abstraction" && oldKind == kind && oldName == name) {
                    old.typed = std::shared_ptr<t_binbuf>(binbuf_new(), binbuf_free);
                    binbuf_add(old.typed.get(), binbuf_getnatom(ob->te_binbuf), binbuf_getvec(ob->te_binbuf));
                }
                gramsci::Connections wires(canvas());
                while (const t_linetraverser* t = wires.next()) {
                    if (t->tr_ob == ob) old.links.push_back({t->tr_ob2, t->tr_outno, t->tr_inno, true});
                    else if (t->tr_ob2 == ob) old.links.push_back({t->tr_ob, t->tr_outno, t->tr_inno, false});
                }
                glist_delete(canvas(), y);
                olds.push_back(std::move(old));
            }
        }
        auto pending = waiting_[oldName];
        waiting_.erase(oldName);
        if (olds.empty()) {
            int x, y;
            spot(x, y);
            olds.push_back({x, y, {}, nullptr});
        }
        olds[0].links.insert(olds[0].links.end(), pending.begin(), pending.end());

        std::vector<std::string> errors;
        const std::string wanted = name;
        for (size_t i = 0; i < olds.size(); ++i) {
            std::string actual = wanted;
            // further instances of an abstraction share its name
            t_gobj* made = create(kind, actual, text, olds[i].x, olds[i].y, olds[i].typed.get());
            if (!made) { errorText = "Pure Data did not create the box"; return false; }
            if (i == 0) name = actual;
            reconnect(made, olds[i].links, name);
            if (i > 0) continue;
            Plan top;
            std::istringstream lines(text);
            std::string header;   // "#N canvas ..." of the box or of the file
            std::getline(lines, header);
            readPlan(lines, top);
            if (isCanvas(made)) {
                // "connections" is unknown when an earlier version is restored: only objects are checked
                std::vector<std::string> own{canvas_getdir(canvas())->s_name};
                if (!absDir.empty()) own.push_back(absDir);
                inspect(reinterpret_cast<t_canvas*>(made), &top, "", errors, kind == "subpatch" ? 0 : 1, own);
            } else {
                errors.push_back("couldn't create [" + name + "]");
            }
        }
        canvas_dirty(canvas(), 1);
        redrawPatch();
        for (size_t i = 0; i < errors.size() && i < 20; ++i) errorText += errors[i] + "\n";
        for (const auto& e : errors) pd_error(this, "gr.agent: %s", e.c_str());
        return true;
    }

    void reconnect(t_gobj* box, const std::vector<ParentLink>& links, const std::string& name) {
        t_object* ob = pd_checkobject(&box->g_pd);
        if (!ob) return;
        for (const auto& l : links) {
            bool alive = false;
            for (t_gobj* y = canvas()->gl_list; y; y = y->g_next)
                if (pd_checkobject(&y->g_pd) == l.other) alive = true;
            if (!alive) continue;
            t_object* from = l.from_box ? ob : l.other;
            t_object* to = l.from_box ? l.other : ob;
            if (l.outlet >= obj_noutlets(from) || l.inlet >= obj_ninlets(to)) {
                waiting_[name].push_back(l);
                continue;
            }
            pd_vmess(&canvas()->gl_pd, gensym("connect"), "iiii", canvas_getindex(canvas(), &from->ob_g), l.outlet,
                     canvas_getindex(canvas(), &to->ob_g), l.inlet);
        }
    }

    // PlugData's editor redraws a canvas only for some messages; boxes made here need to ask for it
    void redrawPatch() {
        if (canvas() && gramsci::filedrop::PlugDataDropWatcher::supported())
            gramsci::filedrop::PlugDataDropWatcher::redraw(canvas());
    }

    void open(const std::string& kind, const std::string& name) {
        const auto boxes = find(kind, name);
        if (boxes.empty() || !isCanvas(boxes.back())) {
            fail(name + " is not in the patch");
            return;
        }
        canvas_vis(reinterpret_cast<t_canvas*>(boxes.back()), 1);
        send({"opened", name});
        outletWords("opened", {name});
    }

    // ------------------------------------------------------------------ explaining the patch

    static constexpr int kMaxDepth = 4, kMaxBoxes = 600;

    static std::string boxText(t_object* ob) {
        char* text = nullptr;
        int length = 0;
        binbuf_gettext(ob->te_binbuf, &text, &length);
        std::string out(text, static_cast<size_t>(length));
        freebytes(text, static_cast<size_t>(length));
        for (char& c : out)
            if (c == '\n' || c == '\t' || c == '\r') c = ' ';
        return out;
    }

    static bool isBroken(t_object* ob) {
        return ob->te_type == T_OBJECT && std::string(class_getname(pd_class(&ob->te_g.g_pd))) == "text";
    }

    // a balloon this object placed
    static bool isOurBalloon(t_object* ob) {
        const t_binbuf* b = ob->te_binbuf;
        if (!b) return false;
        const t_atom* v = binbuf_getvec(b);
        const int n = binbuf_getnatom(b);
        bool text = false, ours = false;
        for (int i = 0; i < n; ++i) {
            if (v[i].a_type != A_SYMBOL) continue;
            if (i == 0) text = std::string(v[i].a_w.w_symbol->s_name) == "gr.text";
            if (std::string(v[i].a_w.w_symbol->s_name) == "@gr-agent") ours = true;
        }
        return text && ours;
    }

    // One canvas of the description; the same walk rebuilds the list when the balloons are placed
    struct Part {
        t_canvas* canvas;
        std::string label;
        bool readOnly;                    // inside an abstraction: no balloons there
        bool onlySelected;
    };

    // the canvases of a scope: "patch", "selection" or "pd" with a name
    bool scopeParts(const std::string& scope, const std::string& name, std::vector<Part>& parts, std::string& error) {
        if (!canvas()) { error = "no patch"; return false; }
        if (scope == "pd") {
            auto boxes = find("subpatch", name);
            if (boxes.empty()) boxes = find("abstraction", name);
            if (boxes.empty() || !isCanvas(boxes.back())) { error = "there is no subpatch or abstraction \"" + name + "\" in this patch"; return false; }
            t_canvas* c = reinterpret_cast<t_canvas*>(boxes.back());
            const bool abstraction = canvas_isabstraction(c);
            parts.push_back({c, std::string(abstraction ? "abstraction " : "subpatch ") + name, abstraction, false});
        } else if (scope == "selection") {
            bool any = false;
            if (canvas()->gl_editor)
                for (t_gobj* y = canvas()->gl_list; y; y = y->g_next)
                    if (glist_isselected(canvas(), y) && pd_checkobject(&y->g_pd) != reinterpret_cast<t_object*>(this)) any = true;
            if (!any) { error = "no object is selected (select them in edit mode, then send the request without leaving it)"; return false; }
            parts.push_back({canvas(), "selected objects of the patch", false, true});
        } else {
            parts.push_back({canvas(), "the patch " + std::string(canvas_getrootfor(canvas())->gl_name->s_name), false, false});
        }
        return true;
    }

    bool wanted(const Part& part, t_gobj* y) {
        t_object* ob = pd_checkobject(&y->g_pd);
        if (!ob || ob == reinterpret_cast<t_object*>(this) || isOurBalloon(ob)) return false;
        return !part.onlySelected || glist_isselected(part.canvas, y);
    }

    bool describe(const std::string& scope, const std::string& name, std::string& out, std::string& error) {
        std::vector<Part> parts;
        if (!scopeParts(scope, name, parts, error)) return false;
        std::vector<int> depth(parts.size(), 0);
        int total = 0;
        for (size_t p = 0; p < parts.size(); ++p) {     // the list grows with the canvases found
            const Part part = parts[p];
            const std::string id = "c" + std::to_string(p);
            out += "canvas " + id + ": " + part.label + (part.readOnly ? " (inside an abstraction: no balloons here)" : "") + "\n";
            int index = 0;
            std::vector<bool> listed;
            for (t_gobj* y = part.canvas->gl_list; y; y = y->g_next, ++index) {
                const bool use = wanted(part, y) && total < kMaxBoxes;
                listed.push_back(use);
                if (!use) continue;
                ++total;
                t_object* ob = pd_checkobject(&y->g_pd);
                const std::string cls = class_getname(pd_class(&y->g_pd));
                const char* type = ob->te_type == T_TEXT ? "comment" : ob->te_type == T_MESSAGE ? "msg"
                                 : ob->te_type == T_ATOM ? "atom" : "obj";
                std::string line = "  " + std::to_string(index) + " " + type + " \"" +
                                   (ob->te_type == T_ATOM ? cls : boxText(ob).substr(0, 400)) + "\" at " +
                                   std::to_string(ob->te_xpix) + " " + std::to_string(ob->te_ypix);
                if (isBroken(ob)) line += " [Pd COULD NOT CREATE THIS OBJECT]";
                if (isCanvas(y)) {
                    t_canvas* sub = reinterpret_cast<t_canvas*>(y);
                    const bool abstraction = canvas_isabstraction(sub);
                    if (depth[p] < kMaxDepth && parts.size() < 40) {
                        line += std::string(" (") + (abstraction ? "abstraction" : "subpatch") + ": canvas c" +
                                std::to_string(parts.size()) + ")";
                        parts.push_back({sub, std::string(abstraction ? "abstraction " : "subpatch ") + sub->gl_name->s_name +
                                                  " (object " + std::to_string(index) + " of " + id + ")",
                                         part.readOnly || abstraction, false});
                        depth.push_back(depth[p] + 1);
                    } else {
                        line += " (contents not listed)";
                    }
                }
                out += line + "\n";
            }
            std::string wires;
            gramsci::Connections cables(part.canvas);
            while (const t_linetraverser* t = cables.next()) {
                const int from = canvas_getindex(part.canvas, &t->tr_ob->ob_g), to = canvas_getindex(part.canvas, &t->tr_ob2->ob_g);
                if (from >= static_cast<int>(listed.size()) || to >= static_cast<int>(listed.size()) ||
                    !listed[static_cast<size_t>(from)] || !listed[static_cast<size_t>(to)])
                    continue;      // never the cables of this object or of balloons
                wires += " " + std::to_string(from) + ":" + std::to_string(t->tr_outno) +
                         (obj_issignaloutlet(t->tr_ob, t->tr_outno) ? "~>" : "->") + std::to_string(to) + ":" + std::to_string(t->tr_inno) + ";";
            }
            out += "  connections (object:outlet -> object:inlet):" + (wires.empty() ? std::string(" none") : wires) + "\n";
        }
        if (total >= kMaxBoxes) out += "(the patch is larger: only the first objects are listed)\n";
        if (total == 0) { error = "there is nothing to explain here"; return false; }
        return true;
    }

    // ---- placing

    struct Rect4 {
        int x, y, w, h;
        bool overlaps(const Rect4& o) const { return x < o.x + o.w && o.x < x + w && y < o.y + o.h && o.y < y + h; }
    };

    // the room a box takes; without a window it is estimated from its text
    static Rect4 rectOf(t_canvas* c, t_gobj* y) {
        t_object* ob = pd_checkobject(&y->g_pd);
        const int x = ob ? ob->te_xpix : 0, top = ob ? ob->te_ypix : 0;
        const std::string text = ob && ob->te_binbuf ? boxText(ob) : "";
        const std::string first = text.substr(0, text.find(' '));
        if ((c->gl_editor && glist_isvisible(c)) || first.rfind("gr.", 0) == 0) {
            int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
            gobj_getrect(y, c, &x1, &y1, &x2, &y2);
            const int zoom = std::max(1, c->gl_zoom);
            if (x2 > x1 && y2 > y1) return {x, top, (x2 - x1) / zoom, (y2 - y1) / zoom};
        }
        static const std::map<std::string, std::pair<int, int>> gui = {
            {"bng", {25, 25}}, {"tgl", {25, 25}}, {"hsl", {150, 22}}, {"vsl", {22, 140}}, {"hradio", {140, 22}},
            {"vradio", {22, 140}}, {"nbx", {90, 22}}, {"vu", {55, 160}}, {"cnv", {100, 60}}};
        const auto it = gui.find(first);
        if (it != gui.end()) return {x, top, it->second.first, it->second.second};
        const int chars = static_cast<int>(text.size());
        const int columns = ob && ob->te_width > 0 ? ob->te_width : 60;
        return {x, top, std::clamp(std::min(chars, columns) * 7 + 14, 30, 500), 20 * std::max(1, (chars + columns - 1) / columns)};
    }

    struct Note {
        std::string kind, title, text, expected;
        int canvasIndex, object;
        std::string fixToken, fixLabel;
        int x, y;                       // where the box was
    };

    static Rect4 balloonSize(const Note& n) {
        const int w = n.kind == "error" ? 250 : 230;
        int lines = 0, line = 0;
        for (const std::string& word : gramsci::balloon::splitText(n.text)) {
            if (word == gramsci::balloon::kBreak) { ++lines; line = 0; continue; }
            const int length = static_cast<int>(word.size());
            if (line && line + 1 + length > (w - 24) / 7) { ++lines; line = length; }
            else line += length + (line ? 1 : 0);
        }
        if (line) ++lines;
        return {0, 0, w, 22 + lines * 17 + 12 + (n.fixToken.empty() ? 0 : 30)};
    }

    // The boxes of a canvas and where its patch ends, before any balloon
    struct Room {
        std::vector<Rect4> taken;
        int right = 0;
    };

    // Creates one balloon next to `target` (or near this object) without covering other boxes
    bool place(t_canvas* c, const Note& n, const Rect4* target, Room& room) {
        std::vector<Rect4>& taken = room.taken;
        auto isFree = [&](const Rect4& r) {
            if (r.x < 0 || r.y < 0) return false;
            for (const auto& o : taken)
                if (r.overlaps(o)) return false;
            return true;
        };
        const int window = c->gl_screenx2 - c->gl_screenx1;
        Rect4 r = balloonSize(n);
        std::string tail = "none";
        bool folded = false, done = false;
        auto sides = [&](int w, int h) {
            const Rect4 t = *target;
            struct Try { int x, y; const char* tail; };
            for (const Try& s : {Try{t.x + t.w + 8, t.y - 2, "left"}, Try{t.x, t.y + t.h + 6, "up"},
                                 Try{t.x - w - 8, t.y - 2, "right"}, Try{t.x, t.y - h - 6, "down"}}) {
                const Rect4 candidate{s.x, s.y, w, h};
                // an unfolded balloon should also be inside the window, or not past the patch
                if (isFree(candidate) && (folded || s.x + w <= std::max({window, room.right + w + 20, 600}))) {
                    r = candidate;
                    tail = s.tail;
                    return true;
                }
            }
            return false;
        };
        if (target) {
            done = sides(r.w, r.h);
            const Rect4 full = r;
            // one column just past the patch, near the height of the target: Pd does not scroll by itself,
            // so nothing goes further than that
            auto column = [&] {
                Rect4 candidate{room.right + 20, std::max(0, target->y - 2), full.w, full.h};
                for (int i = 0; i < 40; ++i, candidate.y += 12)
                    if (isFree(candidate)) {
                        r = candidate;
                        tail = "left";
                        return true;
                    }
                return false;
            };
            const bool close = room.right + 20 - (target->x + target->w) < 260;
            // errors stay unfolded; warnings too if the column is near; the rest folds into an icon
            if (!done && (n.kind == "error" || (n.kind == "warning" && close))) done = column();
            if (!done) {
                folded = true;
                done = sides(40, 22);
                if (!done) { folded = false; r = full; }
            }
            if (!done && !column()) {    // no free spot at all: folded over the corner of its target
                folded = true;
                r = {target->x + target->w + 4, std::max(0, target->y - 12), 40, 22};
                tail = "left";
            }
        } else {
            t_object* me = reinterpret_cast<t_object*>(this);
            r.x = c == canvas() ? me->te_xpix + static_cast<int>(std::round(base_w_)) + 16 : 20;
            r.y = c == canvas() ? me->te_ypix : 20;
            for (int i = 0; i < 400 && !isFree(r); ++i) r.y += 12;
        }

        std::string file = "#X obj " + std::to_string(r.x) + " " + std::to_string(r.y) + " gr.text @balloon " + n.kind +
                           " @width " + std::to_string(balloonSize(n).w) + " @tail " + tail + " @collapsed " +
                           (folded ? "1" : "0") + " @gr-agent 1" + (n.fixToken.empty() ? "" : " @gr-fix " + n.fixToken) +
                           ";\n#A gr-keep 1;\n";
        auto data = [&](const char* selector, const std::string& value) {
            file += std::string("#A gr-data ") + selector;
            for (const auto& word : gramsci::balloon::encode(value)) file += " " + word;
            file += ";\n";
        };
        data("balloontext", n.text);
        data("balloontitle", n.title);
        if (!n.fixToken.empty()) data(("balloonfix " + n.fixToken).c_str(), n.fixLabel);
        t_binbuf* b = binbuf_new();
        binbuf_text(b, file.c_str(), file.size());
        const int before = countBoxes(c);
        evalInto(c, b);
        binbuf_free(b);
        t_gobj* made = boxAt(c, before);
        if (!made || std::string(class_getname(pd_class(&made->g_pd))) == "text") {
            if (made) glist_delete(c, made);
            return false;
        }
        taken.push_back(r);
        return true;
    }

    // removes the balloons placed before, here and in the subpatches
    int removeBalloons(t_canvas* c, int depth) {
        if (!c || depth > kMaxDepth + 1) return 0;
        int removed = 0;
        bool here = false;
        for (t_gobj* y = c->gl_list; y;) {
            t_gobj* next = y->g_next;
            t_object* ob = pd_checkobject(&y->g_pd);
            if (ob && isOurBalloon(ob)) {
                glist_delete(c, y);
                ++removed;
                here = true;
            } else if (isCanvas(y) && !canvas_isabstraction(reinterpret_cast<t_canvas*>(y))) {
                removed += removeBalloons(reinterpret_cast<t_canvas*>(y), depth + 1);
            }
            y = next;
        }
        if (here) {
            canvas_dirty(c, 1);
            if (gramsci::filedrop::PlugDataDropWatcher::supported()) gramsci::filedrop::PlugDataDropWatcher::redraw(c);
        }
        return removed;
    }

    // Places the balloons of the file written by the helper; returns how many, -1 on failure.
    // Each line: canvas, object, expected box text, kind, title, text (see agent_protocol.h)
    int annotate(const std::string& scope, const std::string& name, const std::string& file, std::string& error) {
        std::ifstream f(gragent::nativePath(file), std::ios::binary);
        if (!f) { error = "cannot read " + file; return -1; }
        std::vector<Note> notes;
        std::string line;
        while (std::getline(f, line)) {
            const auto v = gragent::decodeLine(line);
            if (v.size() < 6) continue;
            Note n{v[3], v[4], v[5], v[2], std::atoi(v[0].c_str()), std::atoi(v[1].c_str()), "", "", -1, -1};
            if (v.size() >= 10) {
                n.x = v[6].empty() ? -1 : std::atoi(v[6].c_str());
                n.y = v[7].empty() ? -1 : std::atoi(v[7].c_str());
                n.fixToken = v[8];
                n.fixLabel = v[9];
            }
            notes.push_back(n);
        }
        removeBalloons(canvas(), 0);      // a new explanation replaces the previous one
        std::vector<Part> parts;
        if (!walk(scope, name, parts, error)) return -1;
        // errors first: they get the best places
        std::stable_sort(notes.begin(), notes.end(), [](const Note& a, const Note& b) {
            auto rank = [](const std::string& k) { return k == "error" ? 0 : k == "warning" ? 1 : k == "note" ? 2 : 3; };
            return rank(a.kind) < rank(b.kind);
        });
        // general remarks first of all, next to this object
        std::stable_partition(notes.begin(), notes.end(), [](const Note& n) { return n.object < 0; });

        std::map<t_canvas*, Room> rooms;
        auto roomOf = [&](t_canvas* c) -> Room& {
            auto it = rooms.find(c);
            if (it == rooms.end()) {
                it = rooms.emplace(c, Room()).first;
                for (t_gobj* y = c->gl_list; y; y = y->g_next)
                    if (pd_checkobject(&y->g_pd)) {
                        const Rect4 r = rectOf(c, y);
                        it->second.taken.push_back(r);
                        it->second.right = std::max(it->second.right, r.x + r.w);
                    }
            }
            return it->second;
        };
        beginEdit();
        int made = 0;
        for (const Note& n : notes) {
            Part part = n.canvasIndex >= 0 && n.canvasIndex < static_cast<int>(parts.size())
                            ? parts[static_cast<size_t>(n.canvasIndex)] : parts[0];
            t_canvas* c = part.canvas;
            t_gobj* box = nullptr;
            // the patch may have changed while the AI was answering
            if (n.object >= 0) box = findBox(c, n.object, n.x, n.y, n.expected);
            if (part.readOnly) {          // a remark about the inside of an abstraction goes outside
                c = canvas();
                box = nullptr;
            }
            Rect4 target{};
            if (box) target = rectOf(c, box);
            if (place(c, n, box ? &target : nullptr, roomOf(c))) {
                ++made;
                canvas_dirty(c, 1);
                if (gramsci::filedrop::PlugDataDropWatcher::supported()) gramsci::filedrop::PlugDataDropWatcher::redraw(c);
            }
        }
        if (made == 0 && !notes.empty()) { error = "gr.text could not be created: is the gramsci folder in Pure Data's path?"; return -1; }
        return made;
    }

    // the canvases of a scope in the order of their numbers in the description
    bool walk(const std::string& scope, const std::string& name, std::vector<Part>& parts, std::string& error) {
        if (!scopeParts(scope, name, parts, error)) return false;
        std::vector<int> depth(parts.size(), 0);
        for (size_t p = 0; p < parts.size(); ++p) {
            const Part part = parts[p];
            for (t_gobj* y = part.canvas->gl_list; y; y = y->g_next) {
                // balloons and this object do not count; a selection no longer needs to be selected
                t_object* ob = pd_checkobject(&y->g_pd);
                if (!ob || !isCanvas(y) || depth[p] >= kMaxDepth || parts.size() >= 40) continue;
                if (part.onlySelected && !glist_isselected(part.canvas, y)) continue;
                t_canvas* sub = reinterpret_cast<t_canvas*>(y);
                parts.push_back({sub, "", part.readOnly || canvas_isabstraction(sub) != 0, false});
                depth.push_back(depth[p] + 1);
            }
        }
        return true;
    }

    // The box that was number `index`, at x y, with this text: by its number, else by where it is,
    // else the only one with that text
    t_gobj* findBox(t_canvas* c, int index, int x, int y, const std::string& text) {
        auto matches = [&](t_gobj* g, bool place) {
            t_object* ob = g ? pd_checkobject(&g->g_pd) : nullptr;
            if (!ob || ob == reinterpret_cast<t_object*>(this) || isOurBalloon(ob)) return false;
            if (place && (ob->te_xpix != x || ob->te_ypix != y)) return false;
            return text.empty() || (ob->te_type == T_ATOM) || boxText(ob).rfind(text, 0) == 0;
        };
        const bool placed = x >= 0 && y >= 0;
        t_gobj* box = index >= 0 ? boxAt(c, index) : nullptr;
        if (matches(box, placed)) return box;
        if (placed)
            for (t_gobj* g = c->gl_list; g; g = g->g_next)
                if (matches(g, true)) return g;
        t_gobj* only = nullptr;
        int count = 0;
        for (t_gobj* g = c->gl_list; g && !text.empty(); g = g->g_next)
            if (matches(g, false)) { only = g; ++count; }
        return count == 1 ? only : nullptr;
    }

    // the balloon with this correction, and its canvas
    std::pair<t_gobj*, t_canvas*> findBalloon(t_canvas* c, const std::string& token, int depth) {
        if (!c || depth > kMaxDepth + 1) return {nullptr, nullptr};
        for (t_gobj* y = c->gl_list; y; y = y->g_next) {
            t_object* ob = pd_checkobject(&y->g_pd);
            if (ob && isOurBalloon(ob)) {
                const std::string text = boxText(ob) + " ";
                if (text.find(" @gr-fix " + token + " ") != std::string::npos) return {y, c};
            } else if (isCanvas(y) && !canvas_isabstraction(reinterpret_cast<t_canvas*>(y))) {
                const auto found = findBalloon(reinterpret_cast<t_canvas*>(y), token, depth + 1);
                if (found.first) return found;
            }
        }
        return {nullptr, nullptr};
    }

    // ------------------------------------------------------------------ corrections

    struct Link {
        t_gobj* from;
        int outlet;
        t_gobj* to;
        int inlet;
    };

    static std::vector<Link> linksOf(t_canvas* c, t_gobj* box) {
        std::vector<Link> links;
        gramsci::Connections wires(c);
        while (const t_linetraverser* t = wires.next())
            if (&t->tr_ob->ob_g == box || &t->tr_ob2->ob_g == box)
                links.push_back({&t->tr_ob->ob_g, t->tr_outno, &t->tr_ob2->ob_g, t->tr_inno});
        return links;
    }

    static bool connected(t_canvas* c, const Link& l) {
        gramsci::Connections wires(c);
        while (const t_linetraverser* t = wires.next())
            if (&t->tr_ob->ob_g == l.from && t->tr_outno == l.outlet && &t->tr_ob2->ob_g == l.to && t->tr_inno == l.inlet) return true;
        return false;
    }

    static bool connectBoxes(t_canvas* c, const Link& l) {
        t_object* from = pd_checkobject(&l.from->g_pd);
        t_object* to = pd_checkobject(&l.to->g_pd);
        if (!from || !to || l.outlet < 0 || l.inlet < 0 || l.outlet >= obj_noutlets(from) || l.inlet >= obj_ninlets(to)) return false;
        pd_vmess(&c->gl_pd, gensym("connect"), "iiii", canvas_getindex(c, l.from), l.outlet, canvas_getindex(c, l.to), l.inlet);
        return connected(c, l);
    }

    // a new box from its type and text; nullptr if Pd could not create it
    static t_gobj* makeBox(t_canvas* c, const std::string& type, int x, int y, const std::string& escaped) {
        const std::string file = "#X " + type + " " + std::to_string(x) + " " + std::to_string(y) + " " + escaped + ";\n";
        t_binbuf* b = binbuf_new();
        binbuf_text(b, file.c_str(), file.size());
        const int before = countBoxes(c);
        evalInto(c, b);
        binbuf_free(b);
        t_gobj* made = boxAt(c, before);
        if (made && isCanvas(made)) canvas_loadbang(reinterpret_cast<t_canvas*>(made));
        return made;
    }

    // Applies the operations of the file written by the helper (see agent_app.h). Nothing changes unless
    // every box it mentions is found. `added`: "id x y;" for each new box
    bool applyFix(const std::string& scope, const std::string& name, const std::string& file, std::string& added,
                  std::string& error) {
        std::ifstream f(gragent::nativePath(file), std::ios::binary);
        if (!f) { error = "cannot read " + file; return false; }
        std::vector<std::vector<std::string>> ops;
        std::string line;
        while (std::getline(f, line))
            if (!line.empty()) ops.push_back(gragent::decodeLine(line));
        std::vector<Part> parts;
        if (!walk(scope == "selection" ? "patch" : scope, name, parts, error)) return false;

        // a box is named by four fields: number (-1: added here), x, y, text (or the id)
        std::map<std::string, t_gobj*> boxes;
        auto key = [](const std::vector<std::string>& v, size_t at) {
            return v[at] + "\t" + v[at + 1] + "\t" + v[at + 2] + "\t" + v[at + 3];
        };
        t_canvas* c = nullptr;
        for (const auto& v : ops) {   // resolve everything before changing anything
            if (v.size() < 2) continue;
            const int part = std::atoi(v[1].c_str());
            if (part < 0 || part >= static_cast<int>(parts.size()) || parts[static_cast<size_t>(part)].readOnly) {
                error = "that canvas cannot be changed";
                return false;
            }
            t_canvas* here = parts[static_cast<size_t>(part)].canvas;
            if (c && here != c) { error = "a correction changes one canvas only"; return false; }
            c = here;
            std::vector<size_t> refs;
            const std::string& op = v[0];
            if (((op == "retype" || op == "restore") && v.size() >= 7) || (op == "delete" && v.size() >= 5)) refs = {2};
            else if ((op == "connect" || op == "disconnect") && v.size() >= 12) refs = {2, 7};
            else if (op == "add" && v.size() >= 9) refs = {5};
            else { error = "unknown operation"; return false; }
            if (op == "delete") {     // x y text, for undoing "add"
                t_gobj* g = findBox(c, -1, std::atoi(v[2].c_str()), std::atoi(v[3].c_str()), v[4]);
                if (!g) { error = "the patch changed: [" + v[4] + "] is not there"; return false; }
                boxes["delete\t" + v[2] + "\t" + v[3] + "\t" + v[4]] = g;
                continue;
            }
            for (size_t at : refs) {
                if (v[at] == "-1") continue;             // added by an earlier operation
                t_gobj* g = findBox(c, std::atoi(v[at].c_str()), std::atoi(v[at + 1].c_str()), std::atoi(v[at + 2].c_str()), v[at + 3]);
                if (!g) { error = "the patch changed: [" + v[at + 3] + "] is not there"; return false; }
                if (op == "retype") {
                    t_object* ob = pd_checkobject(&g->g_pd);
                    const std::string text = boxText(ob);
                    if (isCanvas(g) || text.rfind("gr.", 0) == 0 || (ob->te_type != T_OBJECT && ob->te_type != T_MESSAGE)) {
                        error = "[" + text + "] cannot be rewritten";
                        return false;
                    }
                }
                boxes[key(v, at)] = g;
            }
        }
        if (!c) { error = "nothing to do"; return false; }
        beginEdit();
        const int dsp = canvas_suspend_dsp();
        auto lookup = [&](const std::vector<std::string>& v, size_t at) -> t_gobj* {
            const auto it = boxes.find(v[at] == "-1" ? "new\t" + v[at + 3] : key(v, at));
            return it == boxes.end() ? nullptr : it->second;
        };
        auto replaceEverywhere = [&](t_gobj* old, t_gobj* with) {
            for (auto& b : boxes)
                if (b.second == old) b.second = with;
        };
        for (const auto& v : ops) {
            if (v.size() < 2) continue;
            const std::string& op = v[0];
            if (op == "retype" || op == "restore") {   // retype canvas idx x y old new type
                // restoring puts the old text back, even if Pd cannot create it (that was the mistake)
                const bool restore = op == "restore";
                t_gobj* old = lookup(v, 2);
                if (!old) continue;
                t_object* ob = pd_checkobject(&old->g_pd);
                const int x = ob->te_xpix, y = ob->te_ypix;
                const std::string type = ob->te_type == T_MESSAGE ? "msg" : "obj";
                auto links = linksOf(c, old);
                // the new box first, so that the old one stays if Pd cannot create it
                t_gobj* made = makeBox(c, type, x, y, v[6]);
                t_object* nb = made ? pd_checkobject(&made->g_pd) : nullptr;
                if (!nb || (isBroken(nb) && !restore)) {
                    if (made) glist_delete(c, made);
                    error += "couldn't create [" + v[6] + "]\n";
                    continue;
                }
                glist_delete(c, old);
                replaceEverywhere(old, made);
                for (auto l : links) {
                    if (l.from == old) l.from = made;
                    if (l.to == old) l.to = made;
                    // a box Pd cannot create takes no connection made by hand
                    if (!connectBoxes(c, l) && !(restore && isBroken(nb)))
                        error += "a connection of [" + v[6] + "] could not be restored\n";
                }
            } else if (op == "add") {             // add canvas id type text nearIdx nearX nearY nearText
                int x = 20, y = 20;
                if (t_gobj* beside = v[5] == "-1" ? nullptr : lookup(v, 5)) {   // ("near" is a macro on Windows)
                    t_object* ob = pd_checkobject(&beside->g_pd);
                    x = ob->te_xpix;
                    y = ob->te_ypix + 26;
                    Room room;
                    for (t_gobj* g = c->gl_list; g; g = g->g_next)
                        if (pd_checkobject(&g->g_pd) && !isOurBalloon(pd_checkobject(&g->g_pd))) room.taken.push_back(rectOf(c, g));
                    // to the right of the neighbor until nothing is covered
                    const int width = static_cast<int>(v[4].size()) * 7 + 16;
                    auto covered = [&](int px) {
                        for (const auto& r : room.taken)
                            if (r.overlaps({px, y, width, 20})) return true;
                        return false;
                    };
                    for (int i = 0; i < 60 && covered(x); ++i) x += 20;
                }
                t_gobj* made = makeBox(c, v[3] == "msg" ? "msg" : "obj", x, y, v[4]);
                t_object* nb = made ? pd_checkobject(&made->g_pd) : nullptr;
                if (!nb || isBroken(nb)) {
                    if (made) glist_delete(c, made);
                    error += "couldn't create [" + v[4] + "]\n";
                    continue;
                }
                boxes["new\t" + v[2]] = made;
                added += v[2] + " " + std::to_string(x) + " " + std::to_string(y) + ";";
            } else if (op == "connect" || op == "disconnect") {   // canvas ref outlet ref inlet
                t_gobj* from = lookup(v, 2);
                t_gobj* to = lookup(v, 7);
                const Link l{from, std::atoi(v[6].c_str()), to, std::atoi(v[11].c_str())};
                if (!from || !to) {
                    error += "a box of a connection is missing\n";
                } else if (op == "connect") {
                    if (!connected(c, l) && !connectBoxes(c, l)) error += "Pure Data refused a connection\n";
                } else if (connected(c, l)) {
                    pd_vmess(&c->gl_pd, gensym("disconnect"), "iiii", canvas_getindex(c, from), l.outlet, canvas_getindex(c, to), l.inlet);
                }
            } else if (op == "delete") {
                const auto it = boxes.find("delete\t" + v[2] + "\t" + v[3] + "\t" + v[4]);
                if (it != boxes.end() && it->second) {
                    t_gobj* gone = it->second;
                    glist_delete(c, gone);
                    replaceEverywhere(gone, nullptr);
                }
            }
        }
        canvas_resume_dsp(dsp);
        canvas_dirty(c, 1);
        if (gramsci::filedrop::PlugDataDropWatcher::supported()) gramsci::filedrop::PlugDataDropWatcher::redraw(c);
        return true;
    }

    void openOffer() {
        if (offer_name_.empty()) return;
        const std::string kind = offer_kind_, name = offer_name_;
        clearOffer();
        open(kind, name);
    }

    void clearOffer() {
        if (offer_name_.empty()) return;
        {
            gramsci::StateLock lk(stateMutex());
            offer_name_.clear();
        }
        repaint(gramsci::LAYER_MAIN);
    }
};

extern "C" void setup_gr0x2eagent(void) {
    PxAgent::registerClass("gr.agent");
}
