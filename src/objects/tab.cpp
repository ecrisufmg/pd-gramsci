/**
 * @file tab.cpp
 * @brief Modern segmented control and tab bar for Pure Data and PlugData
 *
 * Supports:
 *  - Responsive horizontal segmented tabs
 *  - Floating pill highlight card for active tab with smooth sliding animation (@animate 1)
 *  - Lucide icons inside tabs (lucide:name or lucide:name:Label)
 *  - A label of several words is written with escaped spaces: mouse\ and\ keyboard
 *  - Subtle dividers between inactive segments (modern OS styling)
 *  - Keyboard: Shift+click selects a gr.tab; then arrows change the selection (left/right, and up/down
 *    in a grid) and Return or Escape leave. So does a click on a gr.tab (PlugData: any click). Also the messages prev/next
 *  - Dual output: index (float) and label (symbol); @send <name> also sends them to [receive <name>],
 *    @receive <name> takes the same messages as the inlet (name chosen at creation)
 *  - Resizable with auto-proportional item distribution
 */

#include "gramsci.hpp"
#include "gr_keymon.h"
#include <vector>
#include <string>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <sstream>

struct TabItem {
    std::string text;
    std::string icon;
};

class PxTab : public gramsci::Object<PxTab> {
public:
    static constexpr bool hasLoadbang() { return true; }
    std::vector<TabItem> items;
    int selected_idx = 0;
    bool dark = false;

    float visual_pill_x = 0.0f; // pixel position of highlight card
    float visual_pill_y = 0.0f;
    float visual_pill_w = 0.0f;
    float visual_pill_h = 0.0f;
    float target_pill_x = 0.0f;
    float target_pill_y = 0.0f;
    float target_pill_w = 0.0f;
    float target_pill_h = 0.0f;
    int rows_cfg = 1;
    int cols_cfg = 0;

    bool animate = true;
    int output_mode = 0;        // 0: index on outlet 0 / symbol on outlet 1; 1: value on outlet 0 / index on outlet 1
    std::string send_name;      // @send: every selection also goes to [receive <name>]
    float anim_speed = 0.35f;
    t_clock* anim_clock = nullptr;
    bool anim_running = false;

    gramsci::Color c_bg;
    gramsci::Color c_pill;
    gramsci::Color c_border;
    gramsci::Color c_divider;
    gramsci::Color c_fg;
    gramsci::Color c_fg_active;

    ~PxTab() {
        if (focused() == this) focused() = nullptr;
        stopKeys();
        if (key_clock) clock_free(key_clock);
        if (anim_clock) clock_free(anim_clock);
    }

    // ------------------------------------------------------------------ keyboard
    // Pd has no keyboard focus for externals and #keyname reaches every instance: the instances share
    // which one is selected (Shift+click).
    static PxTab*& focused() {
        static PxTab* who = nullptr;
        return who;
    }

    t_clock* key_clock = nullptr;
    bool keymon_on = false;                  // PlugData: keys read by gr_keymon while selected
    double last_key_time = -1.0;
    std::string last_key;

    void stopKeys() {
        if (!keymon_on) return;
        keymon_on = false;
        gr_keymon::stop();
        clock_unset(key_clock);
    }

    void setFocus(bool on) {
        PxTab* old = focused();
        if (old && old != this) {
            gramsci::StateLock lk(old->stateMutex());
            old->stopKeys();
            focused() = nullptr;
            old->repaint(gramsci::LAYER_MAIN);
        }
        stopKeys();
        focused() = on ? this : nullptr;
        if (on && needsKeyCapture() && gr_keymon::start(true)) {
            keymon_on = true;
            clock_delay(key_clock, 15.0);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    static void onKeyPoll(PxTab* self) {
        gramsci::StateLock lk(self->stateMutex());
        int code = 0;
        while (self->keymon_on && gr_keymon::pop(code)) {
            if (code == gr_keymon::Click || code == 10 || code == 13 || code == 27 || code == gr_keymon::Enter)
                self->setFocus(false);
            else if (code == gr_keymon::Left) self->arrow(-1, 0);
            else if (code == gr_keymon::Right) self->arrow(1, 0);
            else if (code == gr_keymon::Up) self->arrow(0, -1);
            else if (code == gr_keymon::Down) self->arrow(0, 1);
        }
        if (self->keymon_on) clock_delay(self->key_clock, 15.0);
    }

    // left/right walk through all the items; up/down change the row of a grid
    void arrow(int dx, int dy) {
        const int n = static_cast<int>(items.size());
        if (!n) return;
        int rows = 1, cols = 1;
        gridDims(rows, cols);
        const int to = dx ? (selected_idx + dx + n) % n : selected_idx + dy * cols;
        if (to >= 0 && to < n && to != selected_idx) selectTab(to, true);
    }

    void onKeyName(bool down, const std::string& name) {
        if (focused() != this || keymon_on || !down) return;
        const double now = clock_getlogicaltime();
        if (now == last_key_time && name == last_key) return;      // the same press through another route
        last_key_time = now;
        last_key = name;
        if (name == "Escape" || name == "Return") setFocus(false);
        else if (name == "Left") arrow(-1, 0);
        else if (name == "Right") arrow(1, 0);
        else if (name == "Up") arrow(0, -1);
        else if (name == "Down") arrow(0, 1);
    }

    // "\ " is a space inside a label (the backslash comes through in the symbol)
    static std::string unescape(std::string s) {
        for (size_t at = s.find("\\ "); at != std::string::npos; at = s.find("\\ ", at + 1)) s.erase(at, 1);
        return s;
    }
    static std::string escape(const std::string& s) {
        std::string out;
        for (char c : s) {
            if (c == ' ') out += '\\';
            out += c;
        }
        return out;
    }
    void parseWords(const std::string& text) {             // words apart, except at an escaped space
        std::string word;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == ' ') word += text[i++], word += text[i];
            else if (std::isspace(static_cast<unsigned char>(text[i]))) {
                if (!word.empty()) parseItem(word);
                word.clear();
            } else word += text[i];
        }
        if (!word.empty()) parseItem(word);
    }

    void parseItem(const std::string& escaped) {
        const std::string raw = unescape(escaped);
        TabItem item;
        if (raw.rfind("lucide:", 0) == 0) {
            std::string rem = raw.substr(7);
            size_t colon = rem.find(':');
            if (colon != std::string::npos) {
                item.icon = rem.substr(0, colon);
                item.text = rem.substr(colon + 1);
            } else {
                item.icon = rem;
                item.text = "";
            }
        } else {
            item.text = raw;
        }
        items.push_back(item);
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_bg        = Color::fromHSB(0.0f, 0.0f, dark ? 0.16f : 0.90f);
        c_pill      = Color::fromHSB(0.58f, dark ? 0.65f : 0.70f, dark ? 0.88f : 0.60f);
        c_border    = Color::fromHSB(0.0f, 0.0f, dark ? 0.28f : 0.75f);
        c_divider   = Color::fromHSB(0.0f, 0.0f, dark ? 0.24f : 0.78f);
        c_fg        = dark ? Color(0xEE, 0xEE, 0xEE) : Color(0x22, 0x22, 0x22);
        c_fg_active = Color::fromHSB(0.0f, 0.0f, 0.98f);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark        = t.dark();
        c_bg        = t.well;
        c_pill      = t.button;
        c_border    = t.border;
        c_divider   = t.grid;
        c_fg        = t.textDim;
        c_fg_active = gramsci::theme::contrastInk(t.button);
    }

    static bool parseFloat(const std::string& s, float& out) {
        if (s.empty()) return false;
        char* end = nullptr;
        const float v = std::strtof(s.c_str(), &end);
        if (end == s.c_str() || *end != '\0' || !std::isfinite(v)) return false;
        out = v;
        return true;
    }

    bool hasNumericItems() const {
        float dummy = 0.0f;
        for (const auto& it : items)
            if (parseFloat(it.text.empty() ? it.icon : it.text, dummy)) return true;
        return false;
    }

    int findNumericItem(float f) const {
        float v = 0.0f;
        for (size_t i = 0; i < items.size(); ++i)
            if (parseFloat(items[i].text.empty() ? items[i].icon : items[i].text, v) && std::fabs(v - f) < 1e-5f)
                return static_cast<int>(i);
        return -1;
    }

    int findItem(const std::string& query) const {
        for (size_t i = 0; i < items.size(); ++i)
            if (items[i].text == query || (items[i].text.empty() && items[i].icon == query)) return static_cast<int>(i);
        return -1;
    }

    // Items from words; a property field arrives as a single symbol with spaces in it
    void setItems(int argc, t_atom* argv) {
        std::vector<TabItem> old;
        old.swap(items);
        parseWords(gramsci::atomsToText(argc, argv));
        if (items.empty()) items.swap(old);
    }

    std::string itemsText() const {
        std::string out;
        for (const auto& it : items) {
            if (!out.empty()) out += ' ';
            if (it.icon.empty()) out += escape(it.text);
            else out += "lucide:" + it.icon + (it.text.empty() ? "" : ":" + escape(it.text));
        }
        return out;
    }

    void setup(const gramsci::ArgParser& parser) {
        // Parse items from positional arguments or @items
        for (const auto& v : parser.positional()) {
            if (v.is_symbol) {
                parseItem(v.s);
            } else {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%g", v.f);
                parseItem(buf);
            }
        }
        if (items.empty() && parser.has("items")) {
            parseWords(parser.getText("items"));
        }

        if (items.empty()) {
            items.push_back({"One", ""});
            items.push_back({"Two", ""});
            items.push_back({"Three", ""});
        }

        selected_idx = std::clamp(static_cast<int>(parser.getFloat("index sel val", 0.0f)), 0, static_cast<int>(items.size()) - 1);
        animate = parser.getBool("animate anim", true);
        if (parser.has("output mode")) {
            const std::string ms = parser.getString("output mode");
            if (!ms.empty()) output_mode = (ms == "value" || ms == "val" || ms == "item" || ms == "1") ? 1 : 0;
            else output_mode = (parser.getFloat("output mode", 0.0f) != 0.0f) ? 1 : 0;
        }

        rows_cfg = std::clamp(static_cast<int>(parser.getFloat("rows", 1.0f)), 1, 16);
        cols_cfg = std::clamp(static_cast<int>(parser.getFloat("cols", 0.0f)), 0, 64);

        int r_def = 1, c_def = 1;
        gridDims(r_def, c_def);
        float defW = std::max(120.0f, static_cast<float>(c_def) * 48.0f);
        float defH = 26.0f * static_cast<float>(r_def);
        float w = parser.getFloat("width w", defW);
        float h = parser.getFloat("height h", defH);
        setSize(w, h);
        setResizable(true, 40, 20, false);

        setTheme(parser.getBool("dark", false));
        useTheme(parser);
        c_bg        = colorArg(parser, "bg bgcolor", c_bg);
        c_pill      = colorArg(parser, "pillcolor accent", c_pill);
        c_border    = colorArg(parser, "border", c_border);
        c_divider   = colorArg(parser, "divider", c_divider);
        c_fg        = colorArg(parser, "fg textcolor", c_fg);
        c_fg_active = colorArg(parser, "fgactive", c_fg_active);

        snapPill();

        anim_clock = clock_new(this, reinterpret_cast<t_method>(&PxTab::onAnimTick));

        send_name = parser.getString("send");
        const std::string recv = parser.getString("receive");
        if (!recv.empty()) bindExtra(recv.c_str(), kRecvId);     // @receive: same messages as the inlet

        createInlets(1);
        createOutlets(2); // outlet 0: index, outlet 1: symbol

        key_clock = clock_new(this, reinterpret_cast<t_method>(&PxTab::onKeyPoll));
        bindExtra("#keyname", kKeyName);
        bindExtra("luakeys", kKeyName);
    }

    void gridDims(int& rows, int& cols) const {
        const int n = std::max(1, static_cast<int>(items.size()));
        if (cols_cfg > 0) {
            cols = std::clamp(cols_cfg, 1, n);
            rows = (n + cols - 1) / cols;
        } else {
            rows = std::clamp(rows_cfg, 1, n);
            cols = (n + rows - 1) / rows;
        }
    }

    void computePillGeometry(int idx, float& px, float& py, float& pw, float& ph) const {
        if (items.empty()) { px = 2.0f; py = 2.0f; pw = 10.0f; ph = 18.0f; return; }
        int rows = 1, cols = 1;
        gridDims(rows, cols);
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());
        float pad = 2.0f;
        float seg_w = (w - pad * 2.0f) / static_cast<float>(cols);
        float seg_h = (h - pad * 2.0f) / static_cast<float>(rows);
        int r = std::clamp(idx, 0, static_cast<int>(items.size()) - 1) / cols;
        int c = std::clamp(idx, 0, static_cast<int>(items.size()) - 1) % cols;
        px = pad + static_cast<float>(c) * seg_w;
        py = pad + static_cast<float>(r) * seg_h;
        pw = seg_w;
        ph = seg_h;
    }

    void snapPill() {
        computePillGeometry(selected_idx, target_pill_x, target_pill_y, target_pill_w, target_pill_h);
        visual_pill_x = target_pill_x;
        visual_pill_y = target_pill_y;
        visual_pill_w = target_pill_w;
        visual_pill_h = target_pill_h;
    }

    int hitIndex(float x, float y) const {
        if (items.empty()) return -1;
        int rows = 1, cols = 1;
        gridDims(rows, cols);
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());
        float pad = 2.0f;
        float seg_w = std::max(1.0f, (w - pad * 2.0f) / static_cast<float>(cols));
        float seg_h = std::max(1.0f, (h - pad * 2.0f) / static_cast<float>(rows));
        int col = std::clamp(static_cast<int>((x - pad) / seg_w), 0, cols - 1);
        int row = std::clamp(static_cast<int>((y - pad) / seg_h), 0, rows - 1);
        int idx = row * cols + col;
        return (idx >= 0 && idx < static_cast<int>(items.size())) ? idx : -1;
    }

    void onResized(int, int) {
        snapPill();
        repaint(gramsci::LAYER_MAIN);
    }

    void selectTab(int idx, bool emitOutput) {
        if (items.empty()) return;
        selected_idx = std::clamp(idx, 0, static_cast<int>(items.size()) - 1);
        computePillGeometry(selected_idx, target_pill_x, target_pill_y, target_pill_w, target_pill_h);

        if (!animate) {
            visual_pill_x = target_pill_x;
            visual_pill_y = target_pill_y;
            visual_pill_w = target_pill_w;
            visual_pill_h = target_pill_h;
            anim_running = false;
            repaint(gramsci::LAYER_MAIN);
        } else {
            if (!anim_running) {
                anim_running = true;
                clock_delay(anim_clock, 15);
            }
        }

        if (emitOutput) {
            output();
        }
    }

    static constexpr int kRecvId = 100;
    static constexpr int kKeyName = 101;

    void output() {
        if (selected_idx < 0 || selected_idx >= static_cast<int>(items.size())) return;
        const TabItem& it = items[static_cast<size_t>(selected_idx)];
        const std::string& raw = it.text.empty() ? it.icon : it.text;
        t_symbol* name = gensym(raw.c_str());
        if (output_mode == 1) {
            float fv = 0.0f;
            const bool is_num = parseFloat(raw, fv);
            outletFloat(1, static_cast<float>(selected_idx));
            if (is_num) outletFloat(0, fv);
            else outletSymbol(0, name);
            if (!send_name.empty()) {
                t_pd* dest = gensym(send_name.c_str())->s_thing;
                if (dest) {
                    if (is_num) pd_float(dest, fv);
                    else pd_symbol(dest, name);
                }
            }
            return;
        }
        outletSymbol(1, name);
        outletFloat(0, static_cast<float>(selected_idx));
        if (!send_name.empty()) {                       // the same pair, to [receive <send>]: name first, then index
            t_pd* dest = gensym(send_name.c_str())->s_thing;
            if (dest) {
                pd_symbol(dest, name);
                pd_float(dest, static_cast<float>(selected_idx));
            }
        }
    }

    // @receive: messages sent to the bound name act as on the inlet
    void onInlet(int id, t_symbol* s, int argc, t_atom* argv) {
        if (id == kKeyName) {                                       // (down name)
            if (argc < 2 || argv[0].a_type != A_FLOAT || argv[1].a_type != A_SYMBOL) return;
            onKeyName(atom_getfloat(&argv[0]) != 0.0f, atom_getsymbol(&argv[1])->s_name);
            return;
        }
        if (id != kRecvId || !s) return;
        if (s == &s_float && argc > 0) onFloat(0, atom_getfloat(&argv[0]));
        else if (s == &s_symbol && argc > 0) onSymbol(0, atom_getsymbol(&argv[0]));
        else if (s == &s_bang) onBang(0);
        else onAnything(0, s, argc, argv);
    }

    static void onAnimTick(PxTab* self) {
        gramsci::StateLock lk(self->stateMutex());
        float diff_x = self->target_pill_x - self->visual_pill_x;
        float diff_y = self->target_pill_y - self->visual_pill_y;
        float diff_w = self->target_pill_w - self->visual_pill_w;
        float diff_h = self->target_pill_h - self->visual_pill_h;
        if (std::abs(diff_x) < 0.5f && std::abs(diff_y) < 0.5f &&
            std::abs(diff_w) < 0.5f && std::abs(diff_h) < 0.5f) {
            self->visual_pill_x = self->target_pill_x;
            self->visual_pill_y = self->target_pill_y;
            self->visual_pill_w = self->target_pill_w;
            self->visual_pill_h = self->target_pill_h;
            self->anim_running = false;
        } else {
            self->visual_pill_x += diff_x * self->anim_speed;
            self->visual_pill_y += diff_y * self->anim_speed;
            self->visual_pill_w += diff_w * self->anim_speed;
            self->visual_pill_h += diff_h * self->anim_speed;
            clock_delay(self->anim_clock, 16);
        }
        self->repaint(gramsci::LAYER_MAIN);
    }

    void mousePressed(float x, float y, int /*btn*/, int mods) {
        if (mods & 1) {                                  // Shift+click: select for the keyboard (or leave)
            setFocus(focused() != this);
            return;
        }
        if (focused() && focused() != this) focused()->setFocus(false);
        int idx = hitIndex(x, y);
        if (idx >= 0) selectTab(idx, true);
    }

    void mouseDragged(float x, float y, float /*dx*/, float /*dy*/, int mods) {
        if (mods & 1) return;
        int idx = hitIndex(x, y);
        if (idx >= 0 && idx != selected_idx) selectTab(idx, true);
    }

    void draw(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        float r = 5.0f;

        // 1. Container track background
        g.setColor(c_bg);
        g.fillRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, r);

        // Container border
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, r, 1.0f);

        if (items.empty()) return;

        int rows = 1, cols = 1;
        gridDims(rows, cols);
        float pad = 2.0f;
        float seg_w = (w - pad * 2.0f) / static_cast<float>(cols);
        float seg_h = (h - pad * 2.0f) / static_cast<float>(rows);

        // 2. Dividers between inactive segments (horizontal & vertical)
        g.setColor(c_divider);
        for (int row = 1; row < rows; ++row) {
            float div_y = pad + static_cast<float>(row) * seg_h;
            g.drawLine(pad + 3.0f, div_y, w - pad - 3.0f, div_y, 1.0f);
        }
        for (int row = 0; row < rows; ++row) {
            float ry0 = pad + static_cast<float>(row) * seg_h + 3.0f;
            float ry1 = pad + static_cast<float>(row + 1) * seg_h - 3.0f;
            for (int col = 1; col < cols; ++col) {
                int left_i = row * cols + col - 1;
                int right_i = row * cols + col;
                if (left_i != selected_idx && right_i != selected_idx) {
                    float div_x = pad + static_cast<float>(col) * seg_w;
                    g.drawLine(div_x, ry0, div_x, ry1, 1.0f);
                }
            }
        }

        // 3. Highlight Pill Card
        float pill_r = 4.0f;
        g.setColor(gramsci::Color(0, 0, 0, 30));
        g.fillRoundedRect(visual_pill_x, visual_pill_y + 1.0f, visual_pill_w, visual_pill_h, pill_r);
        g.setColor(c_pill);
        g.fillRoundedRect(visual_pill_x, visual_pill_y, visual_pill_w, visual_pill_h, pill_r);

        // 4. Tab Items (text + icon)
        float fs = std::min(seg_h * 0.50f, 9.5f);
        for (size_t i = 0; i < items.size(); ++i) {
            bool is_active = (static_cast<int>(i) == selected_idx);
            g.setColor(is_active ? c_fg_active : c_fg);

            int row = static_cast<int>(i) / cols;
            int col = static_cast<int>(i) % cols;
            float item_center_x = pad + (static_cast<float>(col) + 0.5f) * seg_w;
            float item_center_y = pad + (static_cast<float>(row) + 0.5f) * seg_h;
            const auto& item = items[i];

            float icon_sz = std::min(14.0f, seg_h - 6.0f);
            if (!item.icon.empty() && !item.text.empty()) {
                float tw = textWidth(item.text, fs);
                float total_w = icon_sz + 4.0f + tw;
                float start_x = item_center_x - total_w * 0.5f;

                g.drawLucideIcon(item.icon, start_x, item_center_y - icon_sz * 0.5f, icon_sz, 1.4f, is_active);
                drawTextCY(g, item.text, start_x + icon_sz + 4.0f, item_center_y, tw + 4.0f, fs);
            } else if (!item.icon.empty()) {
                g.drawLucideIcon(item.icon, item_center_x - icon_sz * 0.5f, item_center_y - icon_sz * 0.5f, icon_sz, 1.4f, is_active);
            } else if (!item.text.empty()) {
                float tw = textWidth(item.text, fs);
                drawTextCY(g, item.text, item_center_x - tw * 0.5f, item_center_y, tw + 4.0f, fs);
            }
        }

        // keyboard focus
        if (focused() == this) {
            g.setColor(c_pill);
            g.strokeRoundedRect(1.0f, 1.0f, w - 2.0f, h - 2.0f, r, 2.0f);
        }
    }

    void onFloat(int, float f) {
        if (output_mode == 1 && hasNumericItems()) {
            const int i = findNumericItem(f);
            if (i >= 0) selectTab(i, true);
            return;
        }
        selectTab(static_cast<int>(f), true);
    }

    void onSymbol(int, t_symbol* s) {
        if (!s || !s->s_name) return;
        const int i = findItem(s->s_name);
        if (i >= 0) selectTab(i, true);
    }

    void onBang(int) {
        output();
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;
        const int n = static_cast<int>(items.size());

        if (sel == "set" && argc > 0) {
            if (argv[0].a_type == A_SYMBOL) {
                const int i = findItem(atom_getsymbol(&argv[0])->s_name);
                if (i >= 0) selectTab(i, false);
            } else {
                const float f = atom_getfloat(&argv[0]);
                if (output_mode == 1 && hasNumericItems()) {
                    const int i = findNumericItem(f);
                    if (i >= 0) selectTab(i, false);
                } else {
                    selectTab(static_cast<int>(f), false);
                }
            }
        } else if (sel == "index" && argc > 0) {
            selectTab(static_cast<int>(atom_getfloat(&argv[0])), true);
        } else if (sel == "setindex" && argc > 0) {
            selectTab(static_cast<int>(atom_getfloat(&argv[0])), false);
        } else if (sel == "next") {
            if (n) selectTab((selected_idx + 1) % n, true);
        } else if (sel == "prev") {
            if (n) selectTab((selected_idx - 1 + n) % n, true);
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "send") send_name = (argv[0].a_type == A_SYMBOL) ? atom_getsymbol(&argv[0])->s_name : "";
        else if (sel == "items") {
            setItems(argc, argv);
            selected_idx = std::clamp(selected_idx, 0, static_cast<int>(items.size()) - 1);
            snapPill();
        } else if (sel == "rows") {
            rows_cfg = std::clamp(static_cast<int>(v), 1, 16);
            snapPill();
        } else if (sel == "cols") {
            cols_cfg = std::clamp(static_cast<int>(v), 0, 64);
            snapPill();
        } else if (sel == "output" || sel == "mode") {
            if (argv[0].a_type == A_SYMBOL) {
                const std::string ms = atom_getsymbol(&argv[0])->s_name;
                output_mode = (ms == "value" || ms == "val" || ms == "item" || ms == "1") ? 1 : 0;
            } else {
                output_mode = (v != 0.0f) ? 1 : 0;
            }
        } else if (sel == "animate") animate = (v != 0.0f);
        else if (sel == "dark") {
            clearThemeName();
            setTheme(v != 0.0f);
        }
        else if (sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "accent") c_pill = Color::fromParam(argc, argv, c_pill);
        else if (sel == "border") c_border = Color::fromParam(argc, argv, c_border);
        else if (sel == "divider") c_divider = Color::fromParam(argc, argv, c_divider);
        else if (sel == "fg") c_fg = Color::fromParam(argc, argv, c_fg);
        else if (sel == "fgactive") c_fg_active = Color::fromParam(argc, argv, c_fg_active);
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) { w.msg("setindex", {static_cast<float>(selected_idx)}); }
    void presetOutput() { output(); }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addText("Items", "items", itemsText().c_str());
        b.addInt("Rows", "rows", rows_cfg, 1, 16);
        b.addInt("Columns (0 auto)", "cols", cols_cfg, 0, 64);
        b.addCombo("Output", "output", output_mode, {"index", "value"});
        b.addBool("Animate", "animate", animate);
        b.addText("Send name", "send", send_name.c_str());

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bg", c_bg.toHex().c_str());
        b.addColor("Selected card", "accent", c_pill.toHex().c_str());
        b.addColor("Border", "border", c_border.toHex().c_str());
        b.addColor("Dividers", "divider", c_divider.toHex().c_str());
        b.addColor("Text", "fg", c_fg.toHex().c_str());
        b.addColor("Selected text", "fgactive", c_fg_active.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2etab(void) {
    PxTab::registerClass("gr.tab");
}
