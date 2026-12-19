/**
 * @file text.cpp
 * @brief Dynamic typography, formatted label and clickable web link for Pure Data and PlugData
 *
 * Supports:
 *  - Crisp scalable typography via CoreText (macOS) and vector font
 *  - Any installed font (user and system folders) or font file: @font, [font <name>(, [fonts( lists them
 *    (Pd Vanilla and PlugData 0.9.4 or later)
 *  - Dynamic string formatting (@format "Freq: %.1f Hz")
 *  - Text alignment: left, center, right (@align)
 *  - Configurable font size (@fontsize) and colors (@color, @bg, @border)
 *  - Clickable interactive link mode (@link 1, @url "https://...") that opens
 *    the system browser on click
 *  - Double click edits the text in place (keys by gr_keymon on macOS/Windows): Return breaks the line and each
 *    line follows @align; Esc or a click outside ends.  [edit( also starts it.  Saved with the patch with @keep 1.
 *  - Wordmark (@wordmark 1): the "gr." that starts an object name is drawn in the red of the library
 *  - Click output (bang or the text as a symbol), and optionally a value sent to [receive <name>]
 *    (@send <name>, @sendval <value>): a label can act as a button without visible helper objects
 *  - Resizable; the text keeps its alignment
 *  - Balloon mode (@balloon note|tip|warning|error|fixed): a comment of several lines with an icon, a title
 *    and a pointer to what it is about. The text wraps at the width and the height follows it; a click
 *    on the title folds it to an icon. A balloon is saved with the patch (unless @keep 0).
 *    Messages: balloon <kind|0>, title <words>, collapsed <0/1>, tail left|right|up|down|none;
 *    "<br>" in the text breaks the line. Attributes: @balloon, @title, @collapsed, @tail
 *    A balloon may carry a button for a correction ([gr.agent] puts it): the message
 *    "balloonfix <token> <label>" shows it, a click sends "gr-fix <token>" to the receiver
 *    gr-agent-fix, and "fixed 1" turns the balloon into a green "done" one ("fixed 0" back).
 *    The colors of a balloon depend only on its kind: themes, @dark, @color and @bg do not change
 *    them. The user changes the color of a kind with [gr.config] or [; gramsci balloon tip #RRGGBB(.
 *  - Annotation modes, to document a patch (@number, @section, @cue, @key, or @mode <name>):
 *      number   a colored disc with a centered number (steps of an explanation)
 *      section  a heading with an optional number and a rule, to divide a patch into parts
 *      cue      a card of a performance: "3 Open the reverb" lights up when it receives 3
 *      key      keycaps for a shortcut or a pedal: "Cmd+E | edit mode" (or "--" for the bar)
 *      mouse    a drawn mouse with the button or wheel in color: "Shift+left drag | roll". Words: left,
 *               right, middle, wheel, scroll (up, down), hscroll, double, drag; other parts are keycaps,
 *               and " / " separates alternatives: "left / left drag"
 *    Their color is @fill (note, tip, warning, error, fixed or a color; the default is that of "note").
 *    Marks have no box: what is written on the canvas takes @ink auto|dark|light|#RRGGBB. auto is the text
 *    color of the PlugData canvas theme, and dark in Pd Vanilla. A label with @ink is drawn the same way.
 *    @bg or @showbg 1 give a mark a box.
 */

#include "gramsci.hpp"
#include "gr_fonts.h"
#include "gr_balloon.h"
#include "gr_keymon.h"
#include "gr_textedit.h"
#include <string>
#include <vector>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <thread>
#ifndef _WIN32
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

class PxText : public gramsci::Object<PxText> {
public:
    std::string text = "Text";
    std::string format_str;
    std::string url;
    bool is_link = false;
    bool symbol_out = false;
    bool editable = false;
    std::string send_name;              // @send: a click also sends a value to [receive <name>]
    std::string send_value_text;        // @sendval: the value (a float if it parses as one, else a symbol); empty: the text

    // edição no próprio objeto (duplo clique): Return quebra a linha; as teclas vêm do gr_keymon
    bool editing = false;
    bool sel_dragging = false;
    std::string edit_text;
    size_t caret = 0;
    size_t sel_anchor = 0;
    t_clock* key_clock = nullptr;
    bool keymon_on = false;
    unsigned long last_click_ms = 0;
    float last_click_x = 0.0f, last_click_y = 0.0f;
    bool dark = false;
    bool show_bg = false, show_border = false;

    std::string font_name;      // empty: the default font of the host
    std::string font_style;     // empty: the regular face
    std::shared_ptr<gramsci::fonts::Font> font_;
    std::vector<std::string> families_;   // choices of the properties panel

    std::string align = "left"; // left, center, right
    bool wordmark = false;      // @wordmark: "gr." of object names in red
    float font_size = 12.0f;
    float corner_radius = 0.0f;

    gramsci::Color c_text;
    gramsci::Color c_bg;
    gramsci::Color c_border;
    gramsci::Color c_link;

    // balloon mode
    std::string balloon;                // empty: a plain label; note, tip, warning, error or fixed
    std::string title;                  // empty: the name of the kind
    bool collapsed = false;
    std::string tail = "left";
    float balloon_w = 220.0f, balloon_h = 60.0f;      // size when unfolded
    std::string fix_token, fix_label;   // a correction offered by whoever made the balloon
    bool fixed = false;
    std::vector<std::string> lines_;    // the wrapped text
    gramsci::Color c_kind[gramsci::theme::kBalloonKinds];
    void onBalloonColors() {
        for (int i = 0; i < gramsci::theme::kBalloonKinds; ++i) c_kind[i] = gramsci::theme::balloonColor(i);
    }

    static std::string lowerStr(std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    // tag and tree modes
    bool is_tag = false;
    bool is_tree = false;
    bool tree_vertical = false;
    std::string tag_kind;               // optional category color key (phys, spat, ui, osc, audio, ai, ctl, neutral)

    // annotation modes
    std::string mark;                   // empty, or number, section, cue, key
    std::string fill_;                  // empty: the color of "note"; else a balloon kind or #RRGGBB
    bool active_ = false;               // a cue that is the current one
    bool size_given_ = false;           // @fontsize was typed
    std::string ink_;                   // text straight on the canvas: empty, auto, dark, light or #RRGGBB
    bool box_ = false;                  // a mark with a box, asked with @bg or @showbg

    static bool isMark(const std::string& m) { return m == "number" || m == "section" || m == "cue" || m == "key" || m == "mouse"; }
    static float markFontSize(const std::string& m) {
        return m == "section" ? 14.0f : m == "key" || m == "mouse" ? 11.0f : 12.0f;
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_text   = dark ? Color(0xEE, 0xEE, 0xEE) : Color(0x22, 0x22, 0x22);
        c_bg     = Color::fromHSB(0.0f, 0.0f, dark ? 0.18f : 0.92f);
        c_border = Color::fromHSB(0.0f, 0.0f, dark ? 0.35f : 0.70f);
        c_link   = Color::fromHSB(0.58f, dark ? 0.65f : 0.75f, dark ? 0.88f : 0.55f);
    }

    static constexpr bool followsDefaultTheme() { return false; }      // ink on the canvas
    void onTheme(const gramsci::theme::Theme& t) {
        dark        = t.dark();
        show_bg     = t.background;
        c_bg        = t.surface;
        c_border    = t.border;
        c_text      = t.text;
        c_link      = t.accent;
    }

    void setup(const gramsci::ArgParser& parser) {
        exactTextSizes();      // @fontsize is the size drawn
        text = parser.getText("text label", "");
        format_str = parser.getText("format fmt", "");
        url = parser.getString("url href", "");
        is_link = parser.getBool("link", !url.empty());
        if (url.empty() && parser.has("link")) {
            const std::string ls = parser.getString("link", "");
            if (isUrl(ls) || isPdPatch(ls)) {
                url = ls;
                is_link = true;
            }
        }
        symbol_out = parser.getBool("symbolout", false);
        editable = parser.getBool("editable", false);
        send_name = parser.getString("send", "");
        send_value_text = parser.getText("sendval", "");   // a float or a symbol, kept as written

        align = parser.getString("align", "left");
        wordmark = parser.getBool("wordmark", false);
        font_size = std::max(6.0f, parser.getFloat("fontsize size", 12.0f));
        font_name = parser.getText("font typeface", "");
        font_style = parser.getText("fontstyle", "");
        float number = 0.0f;
        if (isNumber(font_name, number)) {      // old patches used @font for the size
            font_size = std::max(6.0f, number);
            font_name.clear();
        }
        corner_radius = parser.getFloat("radius r", 0.0f);
        if (parser.has("balloon")) {
            balloon = balloonKind(parser.getString("balloon", ""));
            if (balloon.empty() && parser.getString("balloon", "") == "") balloon = parser.getBool("balloon", true) ? "note" : "";
        }
        if (parser.has("tag")) {
            const std::string tv = parser.getString("tag", "");
            if (tv.empty()) is_tag = parser.getBool("tag", true);
            else if (tv == "0" || tv == "off" || tv == "false") is_tag = false;
            else {
                is_tag = true;
                if (tv != "1" && tv != "on" && tv != "true") tag_kind = tv;
            }
        }
        if (parser.has("tree")) {
            is_tree = parser.getBool("tree", true);
        }
        tree_vertical = parser.getBool("vertical", false);
        if (parser.has("mode")) {
            const std::string mv = lowerStr(parser.getString("mode", ""));
            if (mv == "tag") { is_tag = true; is_tree = false; balloon.clear(); }
            else if (mv == "tree") { is_tree = true; is_tag = false; balloon.clear(); }
            else if (mv == "balloon" && balloon.empty()) { balloon = "note"; is_tag = false; is_tree = false; }
            else if (mv == "label" || mv == "off") { is_tag = false; is_tree = false; balloon.clear(); }
        }
        if (is_tag) { is_tree = false; balloon.clear(); }
        if (is_tree) { is_tag = false; balloon.clear(); }
        if ((is_tag || is_tree) && !parser.has("fontsize size")) font_size = 11.0f;
        for (const char* m : {"number", "section", "cue", "key", "mouse"})
            if (parser.has(m) && parser.getBool(m, true)) mark = m;
        if (parser.has("mode") && isMark(lowerStr(parser.getString("mode", "")))) mark = lowerStr(parser.getString("mode", ""));
        if (!mark.empty()) { is_tag = is_tree = false; balloon.clear(); }
        size_given_ = parser.has("fontsize size");
        if (!mark.empty() && !size_given_) font_size = markFontSize(mark);
        title = parser.getText("title", "");
        collapsed = parser.getBool("collapsed", false);
        tail = tailName(parser.getString("tail", "left"), "left");

        // Positional words are the text (a single URL makes the object a link)
        if (text.empty()) {
            std::vector<std::string> words;
            for (const auto& v : parser.positional()) words.push_back(v.raw);
            text = gramsci::joinWords(words);
        }
        if (url.empty() && (isUrl(text) || isPdPatch(text))) {
            url = text;
            is_link = true;
        }
        if (is_link && url.empty() && text.size() >= 2 && text.front() == '[' && text.back() == ']') {
            url = text.substr(1, text.size() - 2) + "-help.pd";
        }
        if (text.empty() && !url.empty()) text = url;
        if (text.empty()) text = mark == "number" || mark == "cue" ? "0" : mark == "key" ? "Space" : mark == "mouse" ? "left" : "Text";

        setTheme(parser.getBool("dark", false));
        useTheme(parser);
        onBalloonColors();
        c_text   = colorArg(parser, "color textcolor fg", c_text);
        c_link   = colorArg(parser, "linkcolor accent", c_link);
        if (parser.has("bg bgcolor")) {
            show_bg = true;
            c_bg = colorArg(parser, "bg bgcolor", c_bg);
        }
        if (parser.has("border")) {
            show_border = true;
            c_border = colorArg(parser, "border", c_border);
        }

        if (parser.has("ink")) setInkName(parser.getText("ink", "auto"));
        box_ = parser.has("bg bgcolor") || parser.getBool("showbg", false);
        if (parser.has("fill")) setFill(parser.getText("fill", ""));
        else if (!mark.empty() && parser.has("color textcolor fg")) setFill(parser.getText("color textcolor fg", ""));

        useFont();
        const float defW = std::max(48.0f, labelWidth() + 16.0f);
        const float defH = std::max(20.0f, font_size + 8.0f);
        setResizable(true, 20, 14, false);
        if (!balloon.empty()) {
            balloon_w = std::max(kMinBalloon, parser.getFloat("width w", 220.0f));
            keepWithPatch(parser);
            layoutBalloon();
        } else if (is_tag || is_tree) {
            keepWithPatch(parser, false);
            float autoW = defW, autoH = defH;
            measureTagTree(autoW, autoH);
            setSize(parser.getFloat("width w", autoW), parser.getFloat("height h", autoH));
        } else if (!mark.empty()) {
            keepWithPatch(parser, false);
            float autoW = defW, autoH = defH;
            measureMark(autoW, autoH);
            setSize(parser.getFloat("width w", autoW), parser.getFloat("height h", autoH));
        } else {
            keepWithPatch(parser, false);                        // rótulo: só guarda com @keep 1
            setSize(parser.getFloat("width w", defW), parser.getFloat("height h", defH));
        }

        createInlets(1);
        createOutlets(1);
        bindExtra("#key", KEY);              // Pd Vanilla e PlugData: código da tecla (o espaço vem por aqui)
        bindExtra("#keyname", KEYNAME);      // (down name)
        bindExtra("luakeys", LUAKEYS);       // PlugData
        key_clock = clock_new(this, reinterpret_cast<t_method>(&PxText::onKeyPoll));
    }

    // where "gr." starts an object name in a line
    static std::vector<size_t> wordmarks(const std::string& line) {
        std::vector<size_t> out;
        for (size_t at = line.find("gr."); at != std::string::npos; at = line.find("gr.", at + 3)) {
            const unsigned char before = at == 0 ? ' ' : static_cast<unsigned char>(line[at - 1]);
            if (before < 128 && !std::isalnum(before)) out.push_back(at);
        }
        return out;
    }

    // ------------------------------------------------------------- balloon
    static constexpr float kMinBalloon = 90.0f;
    static constexpr float kHeader = 22.0f;
    static constexpr float kTail = 8.0f;

    static std::string balloonKind(const std::string& v) {
        if (v == "note" || v == "tip" || v == "warning" || v == "error" || v == "fixed") return v;
        if (v == "1" || v == "on") return "note";
        return "";
    }
    static std::string tailName(const std::string& v, const std::string& fallback) {
        return v == "left" || v == "right" || v == "up" || v == "down" || v == "none" ? v : fallback;
    }
    struct Box { float x, y, w, h; };
    static constexpr float kButtonRow = 30.0f;
    bool hasButton() const { return !fix_token.empty() && !fixed; }
    // the correction button, under the text
    Box button() const {
        const Box b = body();
        const float w = std::min(textWidth(fix_label, 11.0f) + 26.0f, b.w - 16.0f);
        return {b.x + 8.0f, b.y + b.h - kButtonRow + 3.0f, w, 22.0f};
    }
    // the check mark: a balloon of the kind "fixed", or a corrected one ("fixed 1")
    bool showsFixed() const { return fixed || balloon == "fixed"; }
    gramsci::Color kindColor() const {
        return c_kind[std::max(0, gramsci::theme::balloonKindIndex(showsFixed() ? "fixed" : balloon))];
    }
    std::string heading() const {
        if (!title.empty()) return title;
        return balloon == "tip" ? "Tip" : balloon == "warning" ? "Warning" : balloon == "error" ? "Error"
             : balloon == "fixed" ? "Fixed" : "Note";
    }
    // the number a folded balloon shows: a title that starts with one ("3 Envelope")
    std::string marker() const {
        size_t n = 0;
        while (n < title.size() && std::isdigit(static_cast<unsigned char>(title[n]))) ++n;
        return title.substr(0, n);
    }

    // the body of an unfolded balloon: the widget minus the room of the pointer
    Box body() const {
        Box b{0.0f, 0.0f, static_cast<float>(width()), static_cast<float>(height())};
        if (tail == "left") { b.x += kTail; b.w -= kTail; }
        else if (tail == "right") b.w -= kTail;
        else if (tail == "up") { b.y += kTail; b.h -= kTail; }
        else if (tail == "down") b.h -= kTail;
        return b;
    }

    float widthOf(const std::string& s) const { return font_ ? font_->width(s, font_size) : textWidth(s, font_size); }

    void wrap(float room) {
        lines_.clear();
        std::string line;
        for (const std::string& word : gramsci::balloon::splitText(text)) {
            if (word == gramsci::balloon::kBreak) {
                lines_.push_back(line);
                line.clear();
                continue;
            }
            const std::string joined = line.empty() ? word : line + " " + word;
            if (widthOf(joined) <= room) {
                line = joined;
                continue;
            }
            if (!line.empty()) lines_.push_back(line);
            line.clear();
            std::string rest = word;       // a word wider than the balloon is cut between characters
            while (widthOf(rest) > room && rest.size() > 1) {
                size_t n = rest.size();
                do {
                    --n;
                    while (n > 0 && (static_cast<unsigned char>(rest[n]) & 0xC0) == 0x80) --n;
                } while (n > 1 && widthOf(rest.substr(0, n)) > room);
                if (n == 0) break;
                lines_.push_back(rest.substr(0, n));
                rest.erase(0, n);
            }
            line = rest;
        }
        if (!line.empty()) lines_.push_back(line);
    }

    // wraps the text and gives the object the size it needs
    void layoutBalloon() {
        if (balloon.empty()) return;
        if (collapsed) {
            const std::string m = marker();
            setSize(m.empty() ? 26.0f : 30.0f + textWidth(m, 11.0f), kHeader);
            return;
        }
        const bool side = tail == "left" || tail == "right";
        const float room = balloon_w - (side ? kTail : 0.0f) - 16.0f;
        wrap(std::max(20.0f, room));
        const float lineHeight = std::ceil(font_size * 1.35f);
        balloon_h = kHeader + (lines_.empty() ? 0.0f : lineHeight * static_cast<float>(lines_.size()) + 10.0f) +
                    (hasButton() ? kButtonRow : 0.0f) + (tail == "up" || tail == "down" ? kTail : 0.0f);
        setSize(balloon_w, balloon_h);
    }

    void icon(gramsci::Graphics& g, float x, float y, float size) {
        const float s = size / 24.0f;
        auto dot = [&](float cx, float cy) { g.fillEllipse(x + (cx - 1.4f) * s, y + (cy - 1.4f) * s, 2.8f * s, 2.8f * s); };
        auto path = [&](const char* d) { g.strokeSvgPath(d, x, y, size, 1.5f); };
        if (showsFixed()) {                // a check mark
            path("M20 6L9 17L4 12");
        } else if (balloon == "tip") {     // a light bulb
            path("M15 14c.2-1 .7-1.7 1.5-2.5 1-.9 1.5-2.2 1.5-3.5A6 6 0 0 0 6 8c0 1 .2 2.2 1.5 3.5.7.7 1.3 1.5 1.5 2.5");
            path("M9 18h6");
            path("M10 22h4");
        } else if (balloon == "warning") { // a triangle
            path("M12 3L22 20L2 20L12 3");
            path("M12 9v5");
            dot(12.0f, 17.0f);
        } else if (balloon == "error") {   // an octagon
            path("M8 2L16 2L22 8L22 16L16 22L8 22L2 16L2 8L8 2");
            path("M12 7v6");
            dot(12.0f, 17.0f);
        } else {                           // an "i" in a circle
            g.strokeEllipse(x + 2.0f * s, y + 2.0f * s, 20.0f * s, 20.0f * s, 1.5f);
            path("M12 11v6");
            dot(12.0f, 7.5f);
        }
    }

    void drawBalloon(gramsci::Graphics& g) {
        using gramsci::Color;
        const Color kind = kindColor();
        const float luma = 0.299f * kind.r + 0.587f * kind.g + 0.114f * kind.b;
        const Color onKind = luma > 150.0f ? Color(20, 20, 24) : Color(255, 255, 255);
        if (collapsed) {
            const float w = static_cast<float>(width()), h = static_cast<float>(height());
            g.setColor(kind);
            g.fillRoundedRect(0.0f, 0.0f, w, h, 5.0f);
            g.setColor(onKind);
            icon(g, 5.0f, (h - 16.0f) * 0.5f, 16.0f);
            if (!marker().empty()) drawTextCY(g, marker(), 24.0f, h * 0.5f, w - 24.0f, 11.0f);
            return;
        }
        const Box b = body();
        const float tipY = b.y + kHeader * 0.5f, tipX = b.x + 22.0f;
        gramsci::Path pointer;
        if (tail == "left") {
            pointer.moveTo(0.0f, tipY);
            pointer.lineTo(b.x + 1.0f, tipY - 7.0f);
            pointer.lineTo(b.x + 1.0f, tipY + 7.0f);
        } else if (tail == "right") {
            pointer.moveTo(static_cast<float>(width()), tipY);
            pointer.lineTo(b.x + b.w - 1.0f, tipY - 7.0f);
            pointer.lineTo(b.x + b.w - 1.0f, tipY + 7.0f);
        } else if (tail == "up") {
            pointer.moveTo(tipX, 0.0f);
            pointer.lineTo(tipX - 7.0f, b.y + 1.0f);
            pointer.lineTo(tipX + 7.0f, b.y + 1.0f);
        } else if (tail == "down") {
            pointer.moveTo(tipX, static_cast<float>(height()));
            pointer.lineTo(tipX - 7.0f, b.y + b.h - 1.0f);
            pointer.lineTo(tipX + 7.0f, b.y + b.h - 1.0f);
        }
        if (tail != "none") {
            pointer.close();
            g.setColor(kind);
            g.fillPath(pointer);
        }
        // a tinted box under a header of the kind's color; errors have a heavier outline
        const Color ink = Color::fromHex(gramsci::theme::kColorInk);
        g.setColor(Color::lerp(Color::fromHex(gramsci::theme::kColorPaper), kind, 0.12f));
        g.fillRoundedRect(b.x, b.y, b.w, b.h, 5.0f);
        g.setColor(kind);
        g.fillRoundedRect(b.x, b.y, b.w, std::min(kHeader, b.h), 5.0f);
        if (b.h > kHeader) g.fillRect(b.x, b.y + kHeader - 5.0f, b.w, 5.0f);
        const float stroke = balloon == "error" && !fixed ? 2.0f : 1.0f;
        g.strokeRoundedRect(b.x + stroke * 0.5f, b.y + stroke * 0.5f, b.w - stroke, b.h - stroke, 5.0f, stroke);
        g.setColor(onKind);
        icon(g, b.x + 5.0f, b.y + 3.0f, 16.0f);
        std::string head = heading();
        const float headRoom = b.w - 34.0f;
        while (head.size() > 1 && textWidth(head, 11.0f) > headRoom) {
            do { head.pop_back(); } while (!head.empty() && (static_cast<unsigned char>(head.back()) & 0xC0) == 0x80);
        }
        drawTextCY(g, head, b.x + 26.0f, b.y + kHeader * 0.5f, headRoom + 4.0f, 11.0f);
        g.setColor(ink);
        const float lineHeight = std::ceil(font_size * 1.35f);
        float cy = b.y + kHeader + 5.0f + lineHeight * 0.5f;
        const float textEnd = b.y + b.h - (hasButton() ? kButtonRow : 0.0f);
        for (const auto& line : lines_) {
            if (cy + lineHeight * 0.5f > textEnd + 1.0f) break;
            if (font_) font_->draw(g, line, b.x + 8.0f, cy + font_->capHeight(font_size) * 0.5f, font_size, ink);
            else drawTextCY(g, line, b.x + 8.0f, cy, widthOf(line) + 4.0f, font_size);
            cy += lineHeight;
        }
        if (hasButton()) {
            const Box r = button();
            g.setColor(kind);
            g.fillRoundedRect(r.x, r.y, r.w, r.h, 4.0f);
            g.setColor(onKind);
            const float tw = textWidth(fix_label, 11.0f);
            drawTextCY(g, fix_label, r.x + std::max(4.0f, (r.w - tw) * 0.5f), r.y + r.h * 0.5f, tw + 4.0f, 11.0f);
        }
    }

    // ------------------------------------------------------------- tag & tree
    static std::string trimToken(const std::string& s) {
        size_t a = 0, b = s.size();
        while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        return s.substr(a, b - a);
    }

    static std::vector<std::string> splitByAny(const std::string& s, const char* seps) {
        std::vector<std::string> out;
        std::string cur;
        for (char c : s) {
            if (std::strchr(seps, c)) {
                const std::string t = trimToken(cur);
                if (!t.empty()) out.push_back(t);
                cur.clear();
            } else {
                cur += c;
            }
        }
        const std::string t = trimToken(cur);
        if (!t.empty()) out.push_back(t);
        return out;
    }

    std::vector<std::string> tagItems() const {
        auto items = splitByAny(text, "|");
        if (items.empty()) items.push_back(text);
        return items;
    }

    struct TreeLine {
        int depth = 0;
        std::string label;
    };

    std::vector<std::string> treeHorizontalNodes() const {
        if (text.find('>') != std::string::npos || text.find('/') != std::string::npos || text.find('|') != std::string::npos) {
            auto nodes = splitByAny(text, ">/|");
            if (!nodes.empty()) return nodes;
        }
        if (text.find('.') != std::string::npos) {
            auto nodes = splitByAny(text, ".");
            if (!nodes.empty()) return nodes;
        }
        return {text};
    }

    std::vector<TreeLine> treeVerticalLines() const {
        std::vector<TreeLine> out;
        std::vector<std::string> rawLines;
        std::string cur;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\n') { rawLines.push_back(cur); cur.clear(); continue; }
            if (text.compare(i, 4, "<br>") == 0) { rawLines.push_back(cur); cur.clear(); i += 3; continue; }
            cur += text[i];
        }
        rawLines.push_back(cur);
        for (const auto& l : rawLines) {
            size_t spaces = 0;
            while (spaces < l.size() && l[spaces] == ' ') ++spaces;
            const std::string t = trimToken(l);
            if (!t.empty()) out.push_back({static_cast<int>(spaces / 2), t});
        }
        if (out.empty()) out.push_back({0, text});
        return out;
    }

    bool isVerticalTree() const {
        return tree_vertical || text.find('\n') != std::string::npos || text.find("<br>") != std::string::npos;
    }

    gramsci::Color tagAccentColor() const {
        const std::string k = lowerStr(tag_kind);
        if (k == "phys" || k == "physical") return gramsci::Color::fromHSB(0.06f, 0.72f, dark ? 0.88f : 0.72f);
        if (k == "spat" || k == "spatial") return gramsci::Color::fromHSB(0.49f, 0.68f, dark ? 0.85f : 0.62f);
        if (k == "ui" || k == "gui") return gramsci::Color::fromHSB(0.58f, 0.68f, dark ? 0.88f : 0.65f);
        if (k == "osc" || k == "net") return gramsci::Color::fromHSB(0.76f, 0.62f, dark ? 0.88f : 0.65f);
        if (k == "audio" || k == "dsp") return gramsci::Color::fromHSB(0.36f, 0.65f, dark ? 0.82f : 0.56f);
        if (k == "ai" || k == "agent") return gramsci::Color::fromHSB(0.89f, 0.65f, dark ? 0.88f : 0.65f);
        if (k == "ctl" || k == "control") return gramsci::Color::fromHSB(0.12f, 0.72f, dark ? 0.88f : 0.68f);
        if (k == "neutral" || k == "muted") return c_border;
        return c_link;
    }

    gramsci::Color tagTextColor(const gramsci::Color& acc) const {
        // Same hue/tonality as the tag background, adjusted for crisp contrast
        if (dark) {
            return gramsci::Color(
                static_cast<uint8_t>(std::min(255, static_cast<int>(acc.r * 0.65f + 255.0f * 0.35f))),
                static_cast<uint8_t>(std::min(255, static_cast<int>(acc.g * 0.65f + 255.0f * 0.35f))),
                static_cast<uint8_t>(std::min(255, static_cast<int>(acc.b * 0.65f + 255.0f * 0.35f))),
                acc.a);
        }
        return gramsci::Color(
            static_cast<uint8_t>(acc.r * 0.65f),
            static_cast<uint8_t>(acc.g * 0.65f),
            static_cast<uint8_t>(acc.b * 0.65f),
            acc.a);
    }

    static void drawTagIcon(gramsci::Graphics& g, float x, float cy, float size,
                            const gramsci::Color& fg, const gramsci::Color& holeBg) {
        const float s = size / 12.0f;
        const float y0 = cy - 6.0f * s;
        g.setColor(fg);
        gramsci::Path tagPath;
        tagPath.moveTo(x + 1.4f * s, y0 + 1.4f * s);
        tagPath.lineTo(x + 6.0f * s, y0 + 1.4f * s);
        tagPath.lineTo(x + 10.8f * s, y0 + 6.2f * s);
        tagPath.lineTo(x + 6.2f * s, y0 + 10.8f * s);
        tagPath.lineTo(x + 1.4f * s, y0 + 6.0f * s);
        tagPath.close();
        g.fillPathSmooth(tagPath);
        g.setColor(holeBg);
        g.fillRoundedRect(x + 2.9f * s, y0 + 2.9f * s, 2.2f * s, 2.2f * s, 1.1f * s);
    }

    static void drawTreeIcon(gramsci::Graphics& g, float x, float cy, float size, const gramsci::Color& fg) {
        const float s = size / 12.0f;
        const float y0 = cy - 6.0f * s;
        g.setColor(fg);
        g.fillRoundedRect(x + 1.0f * s, y0 + 1.3f * s, 3.8f * s, 2.8f * s, 0.9f * s);
        g.drawLine(x + 2.9f * s, y0 + 4.1f * s, x + 2.9f * s, y0 + 9.5f * s, 1.2f);
        g.drawLine(x + 2.9f * s, y0 + 6.0f * s, x + 6.0f * s, y0 + 6.0f * s, 1.2f);
        g.drawLine(x + 2.9f * s, y0 + 9.5f * s, x + 6.0f * s, y0 + 9.5f * s, 1.2f);
        g.fillRoundedRect(x + 6.0f * s, y0 + 4.7f * s, 4.6f * s, 2.6f * s, 0.8f * s);
        g.fillRoundedRect(x + 6.0f * s, y0 + 8.2f * s, 4.6f * s, 2.6f * s, 0.8f * s);
    }

    float measurePieceWidth(const std::string& s) const {
        return font_ ? font_->width(s, font_size) : textWidth(s, font_size);
    }

    void drawPieceText(gramsci::Graphics& g, const std::string& s, float x, float cy, const gramsci::Color& col) const {
        g.setColor(col);
        if (font_) font_->draw(g, s, x, cy + font_->capHeight(font_size) * 0.5f, font_size, col);
        else drawTextCY(g, s, x, cy, measurePieceWidth(s) + 4.0f, font_size);
    }

    void measureTagTree(float& outW, float& outH) const {
        const float padX = 8.0f;
        const float itemH = std::max(18.0f, font_size + 7.0f);
        if (is_tag) {
            const auto items = tagItems();
            const float iconW = 16.0f;
            float w = 0.0f;
            for (size_t i = 0; i < items.size(); ++i) {
                if (i > 0) w += 6.0f;
                w += iconW + measurePieceWidth(items[i]) + padX * 2.0f;
            }
            outW = std::max(44.0f, std::ceil(w + 2.0f));
            outH = itemH;
            return;
        }
        if (isVerticalTree()) {
            const auto lines = treeVerticalLines();
            const float lh = std::max(18.0f, font_size + 6.0f);
            float maxW = 60.0f;
            for (const auto& l : lines) {
                maxW = std::max(maxW, 14.0f + static_cast<float>(l.depth) * 16.0f + measurePieceWidth(l.label) + 12.0f);
            }
            outW = std::ceil(maxW);
            outH = std::ceil(lh * static_cast<float>(lines.size()) + 4.0f);
            return;
        }
        const auto nodes = treeHorizontalNodes();
        float w = 18.0f;
        for (size_t i = 0; i < nodes.size(); ++i) {
            if (i > 0) w += 14.0f;
            w += measurePieceWidth(nodes[i]) + 14.0f;
        }
        outW = std::max(58.0f, std::ceil(w + 2.0f));
        outH = itemH;
    }

    void drawTag(gramsci::Graphics& g) const {
        const float w = static_cast<float>(width());
        const float h = static_cast<float>(height());
        const auto items = tagItems();
        const gramsci::Color acc = tagAccentColor();
        const gramsci::Color txtCol = tagTextColor(acc);
        const gramsci::Color fillCol = acc.withAlpha(dark ? 0.22f : 0.14f);
        const float padX = 8.0f;
        const float iconW = 16.0f;
        const float pillH = std::min(h, std::max(18.0f, font_size + 7.0f));
        const float py = (h - pillH) * 0.5f;
        const float r = corner_radius > 0.0f ? corner_radius : 5.0f;
        float x = 1.0f;
        for (size_t i = 0; i < items.size(); ++i) {
            const float tw = measurePieceWidth(items[i]);
            const float contentW = iconW + tw;
            const float pw = (items.size() == 1 && w > contentW + padX * 2.0f + 4.0f) ? (w - 2.0f) : (contentW + padX * 2.0f);
            g.setColor(fillCol);
            g.fillRoundedRect(x, py, pw, pillH, r);
            g.setColor(acc.withAlpha(dark ? 0.68f : 0.50f));
            g.strokeRoundedRect(x + 0.5f, py + 0.5f, pw - 1.0f, pillH - 1.0f, r, 1.2f);
            const float cy = py + pillH * 0.5f;
            drawTagIcon(g, x + padX - 1.0f, cy, 11.0f, txtCol, c_bg);
            const float tx = x + padX + iconW;
            drawPieceText(g, items[i], tx, cy, txtCol);
            if (is_link) {
                g.setColor(txtCol.withAlpha(0.65f));
                g.drawLine(tx, cy + font_size * 0.45f, tx + tw, cy + font_size * 0.45f, 1.0f);
            }
            x += pw + 6.0f;
            if (x > w) break;
        }
    }

    void drawTree(gramsci::Graphics& g) const {
        const float w = static_cast<float>(width());
        const float h = static_cast<float>(height());
        if (show_bg) {
            g.setColor(c_bg);
            if (corner_radius > 0.0f) g.fillRoundedRect(0, 0, w, h, corner_radius);
            else g.fillRect(0, 0, w, h);
        }
        if (show_border) {
            g.setColor(c_border);
            if (corner_radius > 0.0f) g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, corner_radius, 1.0f);
            else g.strokeRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 1.0f);
        }
        if (isVerticalTree()) {
            const auto lines = treeVerticalLines();
            const float lh = std::max(18.0f, font_size + 6.0f);
            float cy = lh * 0.5f + 2.0f;
            for (size_t i = 0; i < lines.size(); ++i) {
                const int d = lines[i].depth;
                const float x0 = 6.0f + static_cast<float>(d) * 16.0f;
                if (d > 0) {
                    const float bx = x0 - 10.0f;
                    g.setColor(c_border.withAlpha(0.85f));
                    g.drawLine(bx, cy - lh * 0.5f, bx, cy, 1.0f);
                    g.drawLine(bx, cy, x0 - 3.0f, cy, 1.0f);
                }
                const bool isLeaf = (i + 1 == lines.size());
                const gramsci::Color col = isLeaf ? c_link : (i == 0 && (lines[i].label == "gr" || lines[i].label == "gramsci") ? gramsci::theme::brandRed(dark) : c_text);
                drawPieceText(g, lines[i].label, x0, cy, col);
                cy += lh;
            }
            return;
        }
        const auto nodes = treeHorizontalNodes();
        const float nodeH = std::min(h, std::max(18.0f, font_size + 7.0f));
        const float py = (h - nodeH) * 0.5f;
        const float padX = 7.0f;
        const float rad = corner_radius > 0.0f ? corner_radius : 4.0f;
        drawTreeIcon(g, 2.0f, py + nodeH * 0.5f, 12.0f, c_text.withAlpha(0.75f));
        float x = 18.0f;
        for (size_t i = 0; i < nodes.size(); ++i) {
            if (i > 0) {
                const float cx = x + 4.0f;
                const float cy = py + nodeH * 0.5f;
                g.setColor(c_border.withAlpha(0.95f));
                g.drawLine(cx, cy - 3.5f, cx + 4.0f, cy, 1.2f);
                g.drawLine(cx + 4.0f, cy, cx, cy + 3.5f, 1.2f);
                x += 14.0f;
            }
            const float tw = measurePieceWidth(nodes[i]);
            const float nw = tw + padX * 2.0f;
            const bool isRoot = (i == 0 && (nodes[i] == "gr" || nodes[i] == "gramsci"));
            const bool isLeaf = (i + 1 == nodes.size());
            if (isLeaf) {
                g.setColor(c_link.withAlpha(dark ? 0.22f : 0.14f));
                g.fillRoundedRect(x, py, nw, nodeH, rad);
                g.setColor(c_link.withAlpha(dark ? 0.65f : 0.50f));
                g.strokeRoundedRect(x + 0.5f, py + 0.5f, nw - 1.0f, nodeH - 1.0f, rad, 1.0f);
            } else {
                g.setColor(c_bg.withAlpha(dark ? 0.70f : 0.85f));
                g.fillRoundedRect(x, py, nw, nodeH, rad);
                g.setColor(c_border.withAlpha(0.65f));
                g.strokeRoundedRect(x + 0.5f, py + 0.5f, nw - 1.0f, nodeH - 1.0f, rad, 1.0f);
            }
            const gramsci::Color tc = isRoot ? gramsci::theme::brandRed(dark) : c_text;
            drawPieceText(g, nodes[i], x + padX, py + nodeH * 0.5f, tc);
            x += nw;
        }
    }

    // ------------------------------------------------------------- annotation marks
    gramsci::Color fillColor() const {
        if (fill_.empty()) return c_kind[0];
        const int kind = gramsci::theme::balloonKindIndex(fill_);
        return kind >= 0 ? c_kind[kind] : gramsci::Color::fromHex(fill_);
    }
    static gramsci::Color inkOn(const gramsci::Color& c) {
        const float luma = 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
        return luma > 150.0f ? gramsci::Color(20, 20, 24) : gramsci::Color(255, 255, 255);
    }
    // a kind of balloon, a color (#RRGGBB, h s b, a name) or "default"
    void setFill(const std::string& value) {
        const std::string k = lowerStr(value);
        if (k.empty() || k == "default" || k == "none" || k == "reset") { fill_.clear(); return; }
        if (gramsci::theme::balloonKindIndex(k) >= 0) { fill_ = k; return; }
        std::vector<t_atom> atoms;
        for (const auto& w : gramsci::balloon::splitText(value)) {
            t_atom a;
            float f = 0.0f;
            if (isNumber(w, f)) SETFLOAT(&a, f);
            else SETSYMBOL(&a, gensym(w.c_str()));
            atoms.push_back(a);
        }
        if (!atoms.empty())
            fill_ = gramsci::Color::fromParam(static_cast<int>(atoms.size()), atoms.data(), fillColor()).toHex();
    }

    // ---- the ink of text written straight on the canvas (a mark, or a label with @ink)
    bool onCanvas() const { return mark.empty() ? !ink_.empty() && balloon.empty() && !is_tag && !is_tree : mark != "cue"; }
    bool hasBox() const { return mark.empty() ? show_bg && !onCanvas() : box_; }
    void setInkName(const std::string& value) {
        const std::string k = lowerStr(value);
        if (k.empty() || k == "default" || k == "theme" || k == "reset") ink_.clear();
        else if (k == "auto" || k == "dark" || k == "light") ink_ = k;
        else {
            std::vector<t_atom> atoms;
            for (const auto& w : gramsci::balloon::splitText(value)) {
                t_atom a;
                float f = 0.0f;
                if (isNumber(w, f)) SETFLOAT(&a, f);
                else SETSYMBOL(&a, gensym(w.c_str()));
                atoms.push_back(a);
            }
            if (!atoms.empty())
                ink_ = gramsci::Color::fromParam(static_cast<int>(atoms.size()), atoms.data(), inkColor()).toHex();
        }
    }
    bool autoInk() const { return ink_.empty() || ink_ == "auto"; }
    gramsci::Color inkColor() const {
        if (ink_ == "light") return gramsci::Color(238, 238, 238);
        if (!ink_.empty() && ink_[0] == '#') return gramsci::Color::fromHex(ink_);
        if (autoInk() && box_) return inkOn(c_bg);
        return gramsci::Color::fromHex(gramsci::theme::kColorInk);
    }
    // a font file is drawn as shapes of a known color: it cannot take the host's ink
    void setInk(gramsci::Graphics& g) const {
        if (autoInk() && !box_ && isPlugDataBackend() && !font_) g.setCanvasColor(inkColor());
        else g.setColor(inkColor());
    }
    void inkText(gramsci::Graphics& g, const std::string& s, float x, float cy) const {
        setInk(g);
        if (font_) font_->draw(g, s, x, cy + font_->capHeight(font_size) * 0.5f, font_size, inkColor());
        else drawTextCY(g, s, x, cy, measurePieceWidth(s) + 4.0f, font_size);
    }

    // "3 Open the reverb" -> "3" and "Open the reverb"
    void splitNumber(std::string& number, std::string& rest) const {
        size_t n = 0;
        while (n < text.size() && std::isdigit(static_cast<unsigned char>(text[n]))) ++n;
        if (n > 0 && n < text.size() && !std::isspace(static_cast<unsigned char>(text[n]))) n = 0;
        number = text.substr(0, n);
        rest = trimToken(text.substr(n));
    }

    // "Cmd+E | edit mode" -> keys "Cmd", "E" and "edit mode"
    void splitKeys(std::vector<std::string>& keys, std::string& what) const {
        // "|" or " -- " (a bar cannot be written in a message of gr.ctl or gr.m)
        size_t bar = text.find('|'), after = 1;
        if (bar == std::string::npos) { bar = text.find(" -- "); after = 4; }
        const std::string combo = trimToken(text.substr(0, bar));
        what = bar == std::string::npos ? "" : trimToken(text.substr(bar + after));
        std::string parts = combo;
        if (mark == "mouse")                     // " / " is an alternative: drawn as "/" instead of "+"
            for (size_t at; (at = parts.find(" / ")) != std::string::npos;) parts.replace(at, 3, "+\x01");
        keys = splitByAny(parts, "+");
        if (keys.empty()) keys.push_back(combo.empty() ? "?" : combo);
    }

    static std::string bare(const std::string& key) { return key[0] == '\x01' ? key.substr(1) : key; }
    float keyWidth(const std::string& key) const { return std::max(18.0f, widthOf(key) + 12.0f); }

    // ---- the drawn mouse of the "mouse" mark
    struct Mouse {
        bool is = false, left = false, right = false, wheel = false, up = false, down = false;
        bool sideways = false, twice = false, drag = false;
    };
    static Mouse parseMouse(const std::string& token) {
        Mouse m;
        bool up = false, down = false, scroll = false;
        for (const auto& raw : splitByAny(token, " ")) {
            const std::string w = lowerStr(raw);
            if (w == "left" || w == "click" || w == "lmb") m.left = m.is = true;
            else if (w == "right" || w == "rmb") m.right = m.is = true;
            else if (w == "middle" || w == "mmb") m.wheel = m.is = true;
            else if (w == "wheel") m.wheel = m.is = true;
            else if (w == "scroll") scroll = m.wheel = m.is = true;
            else if (w == "hscroll") m.sideways = m.wheel = m.is = true;
            else if (w == "mouse") m.is = true;
            else if (w == "double" || w == "2x") m.twice = true;
            else if (w == "drag") m.drag = true;
            else if (w == "up") up = true;
            else if (w == "down") down = true;
        }
        if ((m.twice || m.drag) && !m.is) m.left = m.is = true;     // "drag", "double" alone: the left button
        m.up = up || (scroll && !down);
        m.down = down || (scroll && !up);
        return m;
    }

    float mouseW() const { return std::round(font_size * 1.5f); }
    float mouseH() const { return std::round(font_size * 2.1f); }
    float mouseWidth(const Mouse& m) const {
        float w = mouseW();
        if (m.sideways) w += 16.0f;
        else if (m.up || m.down) w += 10.0f;
        if (m.drag) w += 15.0f;
        if (m.twice) w += widthOf("\xC3\x97" "2") + 2.0f;
        return w;
    }
    float tokenWidth(const std::string& token) const {
        const Mouse m = mark == "mouse" ? parseMouse(token) : Mouse();
        return m.is ? mouseWidth(m) : keyWidth(token);
    }

    void drawMouse(gramsci::Graphics& g, const Mouse& m, float x, float h, const gramsci::Color& edge,
                   const gramsci::Color& on) const {
        const gramsci::Color paper(250, 250, 250);
        const float bw = mouseW(), bh = mouseH(), top = std::floor((h - bh) * 0.5f);
        const float r = std::floor(bw * 0.45f), split = std::round(bh * 0.44f), mid = x + bw * 0.5f;
        g.setColor(edge);
        g.fillRoundedRect(x, top, bw, bh, r);
        g.setColor(paper);
        g.fillRoundedRect(x + 1.0f, top + 1.0f, bw - 2.0f, bh - 2.0f, r - 1.0f);
        // a button: a quarter with one round corner (a rounded rectangle, squared on the other three)
        auto button = [&](bool right) {
            const float l = right ? mid : x + 1.0f, w = bw * 0.5f - 1.0f, c = r - 1.0f;
            g.setColor(on);
            g.fillRoundedRect(l, top + 1.0f, w, split - 1.0f, c);
            g.fillRect(right ? l : l + w - c, top + 1.0f, c, c);
            g.fillRect(l, top + split - c, w, c);
        };
        if (m.left) button(false);
        if (m.right) button(true);
        g.setColor(edge);
        g.drawLine(x + 1.0f, top + split, x + bw - 1.0f, top + split, 1.0f);
        g.drawLine(mid, top + 1.0f, mid, top + split, 1.0f);
        const float ww = std::max(4.0f, std::round(bw * 0.28f)), wh = std::round(split * 0.66f);
        const float wx = mid - ww * 0.5f, wy = top + std::round((split - wh) * 0.5f) + 0.5f;
        g.setColor(m.wheel ? on : edge);
        g.fillRoundedRect(wx - 1.0f, wy - 1.0f, ww + 2.0f, wh + 2.0f, (ww + 2.0f) * 0.5f);
        g.setColor(m.wheel ? on : paper);
        g.fillRoundedRect(wx, wy, ww, wh, ww * 0.5f);

        float right = x + bw;
        const float cy = h * 0.5f;
        auto chevron = [&](float cx, float y, float dx, float dy) {      // a tip at (cx, y), opening backwards
            setInk(g);
            g.drawLine(cx - dy * 3.0f - dx * 3.0f, y - dx * 3.0f - dy * 3.0f, cx, y, 1.5f);
            g.drawLine(cx + dy * 3.0f - dx * 3.0f, y + dx * 3.0f - dy * 3.0f, cx, y, 1.5f);
        };
        if (m.sideways) {
            chevron(right + 2.0f, cy, -1.0f, 0.0f);
            chevron(right + 14.0f, cy, 1.0f, 0.0f);
            right += 16.0f;
        } else if (m.up || m.down) {
            if (m.up) chevron(right + 6.0f, cy - 7.0f, 0.0f, -1.0f);
            if (m.down) chevron(right + 6.0f, cy + 7.0f, 0.0f, 1.0f);
            right += 10.0f;
        }
        if (m.drag) {                                                    // four arrows
            const float cx = right + 9.0f;
            setInk(g);
            g.drawLine(cx - 6.0f, cy, cx + 6.0f, cy, 1.0f);
            g.drawLine(cx, cy - 6.0f, cx, cy + 6.0f, 1.0f);
            chevron(cx - 6.0f, cy, -1.0f, 0.0f);
            chevron(cx + 6.0f, cy, 1.0f, 0.0f);
            chevron(cx, cy - 6.0f, 0.0f, -1.0f);
            chevron(cx, cy + 6.0f, 0.0f, 1.0f);
            right += 15.0f;
        }
        if (m.twice) inkText(g, "\xC3\x97" "2", right + 2.0f, cy);
    }

    void measureMark(float& outW, float& outH) const {
        std::string number, rest;
        if (mark == "number") {
            outW = outH = std::ceil(std::max(font_size * 2.0f, widthOf(text) + 10.0f));
        } else if (mark == "section") {
            splitNumber(number, rest);
            const float badge = number.empty() ? 0.0f : font_size + 14.0f;
            outW = std::ceil(std::max(240.0f, badge + widthOf(rest) + 12.0f));
            outH = std::ceil(font_size + 14.0f);
        } else if (mark == "cue") {
            splitNumber(number, rest);
            outW = std::ceil(std::max(200.0f, widthOf(rest) + 44.0f));
            outH = std::ceil(std::max(28.0f, font_size + 14.0f));
        } else {
            std::vector<std::string> keys;
            std::string what;
            splitKeys(keys, what);
            float w = 2.0f;
            for (size_t i = 0; i < keys.size(); ++i) w += tokenWidth(bare(keys[i])) + (i ? 12.0f : 0.0f);
            if (!what.empty()) w += 8.0f + widthOf(what);
            outW = std::ceil(w + 4.0f);
            outH = std::ceil(std::max(22.0f, font_size + 11.0f));
            if (mark == "mouse") outH = std::ceil(std::max(outH, mouseH() + 4.0f));
        }
    }

    // text centered on (cx, cy) at a size of its own
    void centered(gramsci::Graphics& g, const std::string& s, float cx, float cy, float size,
                  const gramsci::Color& color) const {
        g.setColor(color);
        const float w = font_ ? font_->width(s, size) : textWidth(s, size);
        if (font_) font_->draw(g, s, cx - w * 0.5f, cy + font_->capHeight(size) * 0.5f, size, color);
        else drawTextCY(g, s, cx - w * 0.5f, cy, w + 4.0f, size);
    }

    void disc(gramsci::Graphics& g, float cx, float cy, float d, const std::string& number,
              const gramsci::Color& back, const gramsci::Color& ink) const {
        g.setColor(back);
        g.fillEllipse(cx - d * 0.5f, cy - d * 0.5f, d, d);
        float size = size_given_ && mark == "number" ? font_size : d * 0.52f;
        const float room = d - 4.0f, w = font_ ? font_->width(number, size) : textWidth(number, size);
        if (w > room && w > 0.0f) size *= room / w;           // long numbers shrink to fit
        centered(g, number, cx, cy, size, ink);
    }

    void drawMark(gramsci::Graphics& g) const {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        const gramsci::Color fill = fillColor();
        std::string number, rest;
        // no box unless asked for: they sit on the canvas. A cue has its own paper, like a balloon
        if (box_ && mark != "cue") {
            g.setColor(c_bg);
            if (corner_radius > 0.0f) g.fillRoundedRect(0, 0, w, h, corner_radius);
            else g.fillRect(0, 0, w, h);
        }
        if (mark == "number") {
            disc(g, w * 0.5f, h * 0.5f, std::min(w, h), text, fill, inkOn(fill));
        } else if (mark == "section") {
            splitNumber(number, rest);
            const float cy = (h - 3.0f) * 0.5f;
            float x = box_ ? 5.0f : 1.0f;
            if (!number.empty()) {
                const float d = std::min(h - 5.0f, font_size + 7.0f);
                disc(g, x + d * 0.5f, cy, d, number, fill, inkOn(fill));
                x += d + 7.0f;
            }
            inkText(g, rest, x, cy);
            g.setColor(fill);
            g.fillRect(0.0f, h - 2.0f, w, 2.0f);
        } else if (mark == "cue") {
            splitNumber(number, rest);
            const float r = corner_radius > 0.0f ? corner_radius : 6.0f;
            const gramsci::Color paper = gramsci::Color::fromHex(gramsci::theme::kColorPaper);
            const gramsci::Color ink = gramsci::Color::fromHex(gramsci::theme::kColorInk);
            g.setColor(active_ ? fill : gramsci::Color::lerp(paper, fill, 0.12f));
            g.fillRoundedRect(0.0f, 0.0f, w, h, r);
            g.setColor(fill.withAlpha(active_ ? 1.0f : 0.55f));
            g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, r, 1.0f);
            const float d = std::max(10.0f, std::min(h - 6.0f, 24.0f));
            const gramsci::Color badge = active_ ? inkOn(fill) : fill;
            if (!number.empty())
                disc(g, 4.0f + d * 0.5f, h * 0.5f, d, number, badge, active_ ? fill : inkOn(fill));
            drawPieceText(g, rest, number.empty() ? 8.0f : d + 12.0f, h * 0.5f, active_ ? inkOn(fill) : ink);
        } else {
            std::vector<std::string> keys;
            std::string what;
            splitKeys(keys, what);
            const float capH = std::min(h - 2.0f, font_size + 9.0f), top = (h - capH) * 0.5f;
            // the caps have their own paper: they read on a light or a dark canvas
            const gramsci::Color paper(250, 250, 250);
            const gramsci::Color edge = fill_.empty() ? gramsci::Color(140, 143, 150) : fill;
            float x = 1.0f;
            for (size_t i = 0; i < keys.size(); ++i) {
                const std::string key = bare(keys[i]);
                if (i) {
                    const std::string between = keys[i][0] == '\x01' ? "/" : "+";
                    inkText(g, between, x + 6.0f - measurePieceWidth(between) * 0.5f, h * 0.5f);
                    x += 12.0f;
                }
                const Mouse m = mark == "mouse" ? parseMouse(key) : Mouse();
                if (m.is) {
                    drawMouse(g, m, x, h, edge, fill);
                    x += mouseWidth(m);
                    continue;
                }
                const float kw = keyWidth(key);
                g.setColor(edge);
                g.fillRoundedRect(x, top, kw, capH, 4.0f);
                g.setColor(paper);                              // the thicker edge below makes it a key
                g.fillRoundedRect(x + 1.0f, top + 1.0f, kw - 2.0f, capH - 4.0f, 3.0f);
                centered(g, key, x + kw * 0.5f, top + (capH - 2.0f) * 0.5f, font_size,
                         gramsci::Color::fromHex(gramsci::theme::kColorInk));
                x += kw;
            }
            if (!what.empty()) inkText(g, what, x + 8.0f, h * 0.5f);
        }
    }

    // label, balloon, tag, tree or one of the marks
    std::string modeName() const {
        if (!balloon.empty()) return "balloon";
        return is_tag ? "tag" : is_tree ? "tree" : mark.empty() ? "label" : mark;
    }
    void setMode(const std::string& mode) {
        if (mode == modeName()) return;
        if (mode == "balloon") {
            balloon_w = std::max(kMinBalloon, static_cast<float>(width()));
            if (!restoringState()) setKeep(true);
        }
        balloon = mode == "balloon" ? "note" : "";
        is_tag = mode == "tag";
        is_tree = mode == "tree";
        mark = isMark(mode) ? mode : "";
        active_ = false;
        if (!size_given_) font_size = !mark.empty() ? markFontSize(mark) : is_tag || is_tree ? 11.0f : 12.0f;
        if (restoringState() || !balloon.empty()) return;      // the saved size stands
        float w = std::max(48.0f, labelWidth() + 16.0f), h = std::max(20.0f, font_size + 8.0f);
        if (!mark.empty()) measureMark(w, h);
        else if (is_tag || is_tree) measureTagTree(w, h);
        setSize(w, h);
    }

    // ------------------------------------------------------------- fonts
    static bool isNumber(const std::string& s, float& out) {
        if (s.empty()) return false;
        char* end = nullptr;
        out = std::strtof(s.c_str(), &end);
        return end && *end == '\0';
    }

    static bool isFontFile(const std::string& s) {
        const std::string k = gramsci::fonts::key(s);
        if (k.size() < 4) return false;
        const std::string ext = k.substr(k.size() - 4);
        return ext == ".ttf" || ext == ".otf" || ext == ".ttc" || ext == ".otc";
    }

    // PlugData draws the glyphs as SVG paths, which exists from 0.9.4 on
    bool canUseFonts() const { return !isPlugDataBackend() || gramsci::isPlugDataLuaHost(); }

    // Loads the face asked by font_name and font_style; the name is kept even when it is not found
    void useFont() {
        font_.reset();
        if (font_name.empty() || gramsci::fonts::key(font_name) == "default") {
            font_name.clear();
            return;
        }
        if (!canUseFonts()) {
            pd_error(this, "gr.text: choosing a font needs Pure Data Vanilla or plugdata 0.9.4 or later");
            return;
        }
        gramsci::fonts::Face face;
        bool found = false;
        if (isFontFile(font_name)) {             // a file: relative to the patch
            std::string path = font_name;
            const bool absolute = path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':');
            if (!absolute && canvas()) path = std::string(canvas_getdir(canvas())->s_name) + "/" + path;
            for (const auto& f : gramsci::fonts::facesInFile(path)) {
                if (!found || gramsci::fonts::styleScore(f.style, font_style) >
                                  gramsci::fonts::styleScore(face.style, font_style)) face = f;
                found = true;
            }
        } else {                                 // an installed font, perhaps installed just now
            found = gramsci::fonts::find(font_name, font_style, face) ||
                    gramsci::fonts::find(font_name, font_style, face, true);
        }
        if (found) font_ = gramsci::fonts::Font::load(face);
        if (!font_)
            pd_error(this, found ? "gr.text: cannot read the font \"%s\""
                                 : "gr.text: font \"%s\" not found (send [fonts( to list the installed ones)",
                     font_name.c_str());
    }

    float labelWidth() const {
        return font_ ? font_->width(text, font_size) : textWidth(text, font_size);
    }

    // [fonts <filter>( prints the installed families and their styles
    void listFonts(const std::string& filter) const {
        const std::string wanted = gramsci::fonts::key(filter);
        std::map<std::string, std::pair<std::string, std::vector<std::string>>> list;
        for (const auto& f : gramsci::fonts::catalog(true)) {
            auto& entry = list[gramsci::fonts::key(f.family)];
            if (entry.first.empty()) entry.first = f.family;
            if (std::find(entry.second.begin(), entry.second.end(), f.style) == entry.second.end())
                entry.second.push_back(f.style);
        }
        int shown = 0;
        for (const auto& e : list) {
            if (!wanted.empty() && e.first.find(wanted) == std::string::npos) continue;
            std::string styles;
            for (const auto& s : e.second.second) styles += (styles.empty() ? "" : ", ") + s;
            post("gr.text: %s  (%s)", e.second.first.c_str(), styles.c_str());
            ++shown;
        }
        post("gr.text: %d font famil%s", shown, shown == 1 ? "y" : "ies");
    }

    // Styles offered by the properties panel (any other style name works by message)
    std::vector<std::string> styleChoices() const {
        std::vector<std::string> out = {"Regular", "Italic", "Bold", "Bold Italic", "Light", "Medium",
                                        "Semibold", "Black"};
        if (!font_style.empty() && styleIndex(out) < 0) out.push_back(font_style);
        return out;
    }
    int styleIndex(const std::vector<std::string>& choices) const {
        const std::string k = gramsci::fonts::key(font_style.empty() ? "Regular" : font_style);
        for (size_t i = 0; i < choices.size(); ++i)
            if (gramsci::fonts::key(choices[i]) == k) return static_cast<int>(i);
        return -1;
    }

    // Only web, mail addresses, and .pd patches are opened
    static bool isUrl(const std::string& s) {
        return s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0 || s.rfind("mailto:", 0) == 0;
    }
    static bool isPdPatch(const std::string& s) {
        return s.size() >= 3 && s.compare(s.size() - 3, 3, ".pd") == 0;
    }

    // printf-style template with at most one conversion; anything else is refused, because a
    // mismatched conversion would crash Pd
    bool applyFormat(const t_atom& value, std::string& out) const {
        const std::string& f = format_str;
        size_t conv = std::string::npos;
        for (size_t i = 0; i < f.size(); ++i) {
            if (f[i] != '%') continue;
            if (i + 1 < f.size() && f[i + 1] == '%') { ++i; continue; }
            size_t j = i + 1;
            while (j < f.size() && std::strchr("-+ #0", f[j])) ++j;
            int digits = 0;
            while (j < f.size() && (std::isdigit(static_cast<unsigned char>(f[j])) || f[j] == '.')) { ++j; ++digits; }
            if (conv != std::string::npos || digits > 6 || j >= f.size() || !std::strchr("diouxXcfFeEgGaAs", f[j])) return false;
            conv = j;
            i = j;
        }
        char buf[512];
        if (conv == std::string::npos) {
            std::snprintf(buf, sizeof buf, f.c_str(), 0);
        } else {
            const char c = f[conv];
            const bool number = value.a_type == A_FLOAT;
            const float v = atom_getfloat(const_cast<t_atom*>(&value));
            if (c == 's') {
                const std::string word = gramsci::atomsToText(1, &value);
                std::snprintf(buf, sizeof buf, f.c_str(), word.c_str());
            } else if (!number) {
                return false;
            } else if (std::strchr("dic", c)) {
                std::snprintf(buf, sizeof buf, f.c_str(), static_cast<int>(v));
            } else if (std::strchr("ouxX", c)) {
                std::snprintf(buf, sizeof buf, f.c_str(), static_cast<unsigned>(static_cast<long long>(v)));
            } else {
                std::snprintf(buf, sizeof buf, f.c_str(), static_cast<double>(v));
            }
        }
        out = buf;
        return true;
    }

    void showValue(const t_atom& value) {
        if (format_str.empty()) {
            text = gramsci::atomsToText(1, &value);
        } else if (!applyFormat(value, text)) {
            pd_error(this, "gr.text: cannot use format \"%s\" with this value", format_str.c_str());
            return;
        }
        layoutBalloon();
        repaint(gramsci::LAYER_MAIN);
    }

    static void appendUtf8(std::string& out, int cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    void stopEditing() {
        if (!editing) return;
        editing = false;
        text = edit_text;
        if (keymon_on) { gr_keymon::stop(); keymon_on = false; }
        beginEdit();
        repaint(gramsci::LAYER_ALL);
    }

    // 8 backspace, 10/13 Return (com Cmd/Ctrl quebra a linha; sozinho confirma), 27 Esc
    static bool commandDown() {
#ifdef __APPLE__
        return (CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState) & kCGEventFlagMaskCommand) != 0;
#else
        return false;
#endif
    }

    gramsci::TextEdit makeEdit() const { return gramsci::TextEdit{edit_text, caret, sel_anchor}; }
    void applyEdit(const gramsci::TextEdit& ed) {
        edit_text = ed.text;
        caret = ed.caret;
        sel_anchor = ed.anchor;
        text = edit_text;
        beginEdit();
        repaint(gramsci::LAYER_ALL);
    }

    size_t indexAtPoint(float px, float py) {
        const float w = static_cast<float>(width()), h = static_cast<float>(height());
        std::vector<std::string> lines;
        {
            std::string cur;
            for (char c : edit_text) {
                if (c == '\n') { lines.push_back(cur); cur.clear(); }
                else cur += c;
            }
            lines.push_back(cur);
        }
        const float lh = font_size * 1.25f;
        const float total = lh * static_cast<float>(lines.size());
        const float topY = (h - total) * 0.5f;
        int li = static_cast<int>(std::floor((py - topY) / std::max(1.0f, lh)));
        li = std::clamp(li, 0, std::max(0, static_cast<int>(lines.size()) - 1));
        size_t start = 0;
        for (int k = 0; k < li; ++k) start += lines[static_cast<size_t>(k)].size() + 1;
        const std::string& line = lines[static_cast<size_t>(li)];
        const float lw = widthOf(line);
        float lx = 4.0f;
        if (align == "center") lx = (w - lw) * 0.5f;
        else if (align == "right") lx = w - lw - 4.0f;
        gramsci::TextEdit ed = makeEdit();
        return ed.indexFromX(px - lx, [&](const std::string& s) { return widthOf(s); }, start, start + line.size());
    }

    void handleKey(int code) {
        if (code == 27) { stopEditing(); return; }
        auto ed = makeEdit();
        if (code == 10 || code == 13) {
            ed.replaceSelection("\n");
            applyEdit(ed);
            return;
        }
        if (ed.handleKey(code, true)) applyEdit(ed);
    }

    static void onKeyPoll(PxText* self) {
        if (!self->editing) return;
        int code = 0;
        while (self->editing && gr_keymon::pop(code)) {
            if (code == 27 || code == gr_keymon::Enter || code == gr_keymon::Click) { self->stopEditing(); return; }
            self->handleKey(code);
        }
        if (self->editing) clock_delay(self->key_clock, 15.0);
    }

    void startEditing() {
        if (editing) return;
        editing = true;
        edit_text = text;
        caret = edit_text.size();
        sel_anchor = caret;
        sel_dragging = false;
        if (needsKeyCapture() && gr_keymon::start(true)) keymon_on = true;   // PlugData 0.9.3
        clock_delay(key_clock, 15.0);
        beginEdit();
        repaint(gramsci::LAYER_ALL);
    }

    void menuOpen() { startEditing(); }         // PlugData: duplo clique no modo edição / "Open lua editor"
    static constexpr bool menuOpenUsesArguments() { return false; }   // Open edits the text; Ctrl/Cmd+R edits the args

    void onResized(int w, int) {
        // dragging changes the width of a balloon; its height follows the text
        if (!balloon.empty()) {
            if (static_cast<float>(w) >= kMinBalloon) balloon_w = static_cast<float>(w);
            layoutBalloon();
        }
        repaint(gramsci::LAYER_MAIN);
    }
    // a folded balloon is saved with its unfolded size
    void savedSize(int& w, int& h) const {
        if (balloon.empty() || !collapsed) return;
        w = static_cast<int>(std::round(balloon_w));
        h = static_cast<int>(std::round(balloon_h));
    }

    void openUrl() {
        if (url.empty()) return;
        if (isPdPatch(url)) {
            t_symbol* pd_sym = gensym("pd");
            if (pd_sym->s_thing) {
                std::string dir = canvas() ? canvas_getdir(canvas())->s_name : ".";
                std::string file = url;
                const size_t slash = url.rfind('/');
                if (slash != std::string::npos) {
                    if (url[0] == '/') dir = url.substr(0, slash);
                    else dir += "/" + url.substr(0, slash);
                    file = url.substr(slash + 1);
                }
                t_atom args[2];
                SETSYMBOL(&args[0], gensym(file.c_str()));
                SETSYMBOL(&args[1], gensym(dir.c_str()));
                pd_typedmess(pd_sym->s_thing, gensym("open"), 2, args);
            }
            return;
        }
        if (!isUrl(url)) {
            pd_error(this, "gr.text: only http, https, mailto and .pd links are opened (got \"%s\")", url.c_str());
            return;
        }
#ifdef _WIN32
        pdgui_vmess("::pd_menucommands::menu_openfile", "s", url.c_str());
#else
        // no shell: the address is passed as a single argument
#ifdef __APPLE__
        const char* program = "/usr/bin/open";
#else
        const char* program = "xdg-open";
#endif
        const char* argv[] = {program, url.c_str(), nullptr};
        pid_t pid = 0;
        if (posix_spawnp(&pid, program, nullptr, nullptr, const_cast<char**>(argv), environ) == 0)
            std::thread([pid] { int status = 0; waitpid(pid, &status, 0); }).detach();
#endif
    }

    void mousePressed(float x, float y, int /*btn*/, int mods) {
        const unsigned long now = static_cast<unsigned long>(clock_getsystime());
        const bool dbl = (mods & 4) != 0 ||                                  // duplo clique do editor do Pd
                         ((now - last_click_ms) < 400 && std::fabs(x - last_click_x) < 4.0f &&
                          std::fabs(y - last_click_y) < 4.0f);
        last_click_ms = now;
        last_click_x = x;
        last_click_y = y;
        if (dbl && balloon.empty()) { startEditing(); return; }   // duplo clique: editar o texto
        if (editing) {
            caret = indexAtPoint(x, y);
            if (!(mods & 1)) sel_anchor = caret;
            sel_dragging = true;
            repaint(gramsci::LAYER_ALL);
            return;
        }
        if (canvas() && canvas()->gl_edit) return;         // modo edição: o clique só seleciona/arrasta
        if (editable && balloon.empty()) { startEditing(); return; }
        if (!balloon.empty() && !collapsed && hasButton()) {
            const Box r = button();
            if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) {
                t_symbol* receiver = gensym("gr-agent-fix");
                if (!receiver->s_thing) {
                    pd_error(this, "gr.text: no [gr.agent] is open to apply this correction");
                    return;
                }
                t_atom a;
                SETSYMBOL(&a, gensym(fix_token.c_str()));
                pd_typedmess(receiver->s_thing, gensym("gr-fix"), 1, &a);
                return;
            }
        }
        // the title folds a balloon; a click on a folded one unfolds it
        if (!balloon.empty() && (collapsed || (y >= body().y && y < body().y + kHeader))) {
            beginEdit();
            collapsed = !collapsed;
            layoutBalloon();
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (is_link) {
            openUrl();
        }
        if (!send_name.empty()) sendClick();
        output();
    }

    // bang; the text with @symbolout; a numbered disc or cue gives its number
    void output() {
        if (symbol_out) {
            outletSymbol(0, gensym(text.c_str()));
            return;
        }
        if (mark == "number" || mark == "cue") {
            std::string number, rest;
            splitNumber(number, rest);
            float value = 0.0f;
            if (isNumber(mark == "cue" ? number : text, value)) {
                outletFloat(0, value);
                return;
            }
        }
        outletBang(0);
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (!editing || !sel_dragging) return;
        caret = indexAtPoint(x, y);
        repaint(gramsci::LAYER_ALL);
    }

    void mouseReleased(float, float, int) { sel_dragging = false; }

    // a click can also reach a [receive] by name, with a value (so a label can act as a button)
    void sendClick() {
        t_symbol* name = gensym(send_name.c_str());
        if (!name->s_thing) return;
        if (send_value_text.empty()) {               // no @sendval: the text itself
            pd_symbol(name->s_thing, gensym(text.c_str()));
            return;
        }
        char* end = nullptr;
        const double d = std::strtod(send_value_text.c_str(), &end);
        if (end && *end == '\0') pd_float(name->s_thing, static_cast<float>(d));
        else pd_symbol(name->s_thing, gensym(send_value_text.c_str()));
    }

    void draw(gramsci::Graphics& g) {
        g.exactText();
        if (!mark.empty() && !editing) {
            drawMark(g);
            return;
        }
        if (!balloon.empty()) {
            drawBalloon(g);
            return;
        }
        if (is_tag) {
            drawTag(g);
            return;
        }
        if (is_tree) {
            drawTree(g);
            return;
        }
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        // Background fill if not transparent
        if (hasBox()) {
            g.setColor(c_bg);
            if (corner_radius > 0.0f) g.fillRoundedRect(0, 0, w, h, corner_radius);
            else g.fillRect(0, 0, w, h);
        }

        // Border if not transparent
        if (show_border) {
            g.setColor(c_border);
            if (corner_radius > 0.0f) g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, corner_radius, 1.0f);
            else g.strokeRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 1.0f);
        }

        // Render text
        const bool canvasInk = onCanvas() && !is_link;
        gramsci::Color cur_color = is_link ? c_link : canvasInk ? inkColor() : c_text;
        auto useInk = [&] {
            if (canvasInk) setInk(g);
            else g.setColor(cur_color);
        };
        useInk();

        // várias linhas: Return (ou <br>) quebra a linha e cada uma segue o alinhamento
        std::vector<std::string> lines;
        {
            const std::string& src = editing ? edit_text : text;
            std::string cur;
            for (size_t i = 0; i < src.size(); ++i) {
                if (src[i] == '\n') { lines.push_back(cur); cur.clear(); continue; }
                if (src.compare(i, 4, "<br>") == 0) { lines.push_back(cur); cur.clear(); i += 3; continue; }
                cur += src[i];
            }
            lines.push_back(cur);
        }
        const float lh = font_size * 1.25f;
        const float total = lh * static_cast<float>(lines.size());
        float cy = (h - total) * 0.5f + lh * 0.5f;
        float caret_x = 0.0f, caret_y = 0.0f, caret_h = font_size;
        bool has_caret = false;
        for (size_t i = 0; i < lines.size(); ++i) {
            const float lw = widthOf(lines[i]);
            float lx = 4.0f;
            if (align == "center") lx = std::max(2.0f, (w - lw) * 0.5f);
            else if (align == "right") lx = std::max(2.0f, w - lw - 4.0f);
            // a piece of the line, `at` pixels after its start
            auto piece = [&](const std::string& part, float at, const gramsci::Color& color) {
                if (canvasInk && color.r == cur_color.r && color.g == cur_color.g && color.b == cur_color.b) setInk(g);
                else g.setColor(color);
                const float baseline = font_ ? cy + font_->capHeight(font_size) * 0.5f : 0.0f;
                if (font_) font_->draw(g, part, lx + at, baseline, font_size, color);
                else drawTextCY(g, part, lx + at, cy, widthOf(part) + 4.0f, font_size);
            };
            if (wordmark && !editing) {
                size_t from = 0;
                for (const size_t mark : wordmarks(lines[i])) {
                    if (mark > from)
                        piece(lines[i].substr(from, mark - from), widthOf(lines[i].substr(0, from)), cur_color);
                    // light text means a dark background: there the lighter red
                    const bool onDark = 0.299f * cur_color.r + 0.587f * cur_color.g + 0.114f * cur_color.b > 128.0f;
                    piece("gr.", widthOf(lines[i].substr(0, mark)), gramsci::theme::brandRed(onDark));
                    from = mark + 3;
                }
                if (from < lines[i].size()) piece(lines[i].substr(from), widthOf(lines[i].substr(0, from)), cur_color);
                useInk();
            } else if (font_) {
                const float baseline = cy + font_->capHeight(font_size) * 0.5f;
                font_->draw(g, lines[i], lx, baseline, font_size, cur_color);
                if (is_link && lines.size() == 1)
                    g.drawLine(lx, baseline + std::max(1.5f, font_size * 0.12f), lx + lw,
                               baseline + std::max(1.5f, font_size * 0.12f), 1.0f);
            } else {
                drawTextCY(g, lines[i], lx, cy, lw + 4.0f, font_size);
            }
            if (editing) {                    /* marca onde o caret e a seleção estão */
                size_t start = 0;
                for (size_t k = 0; k < i; ++k) start += lines[k].size() + 1;
                const size_t lineEnd = start + lines[i].size();
                if (caret != sel_anchor) {
                    const size_t s0 = std::max(start, std::min(caret, sel_anchor));
                    const size_t s1 = std::min(lineEnd, std::max(caret, sel_anchor));
                    if (s1 > s0) {
                        const float sx = lx + widthOf(lines[i].substr(0, s0 - start));
                        const float sw = widthOf(lines[i].substr(s0 - start, s1 - s0));
                        g.setColor(gramsci::Color(79, 140, 255, 90));
                        g.fillRoundedRect(sx, cy - caret_h * 0.5f, std::max(2.0f, sw), caret_h, 2.0f);
                    }
                }
                if (caret >= start && caret <= lineEnd) {
                    const std::string before = lines[i].substr(0, caret - start);
                    caret_x = lx + widthOf(before);
                    caret_y = cy;
                    has_caret = true;
                }
            }
            cy += lh;
        }
        if (has_caret) {
            useInk();
            g.drawLine(caret_x + 1.0f, caret_y - caret_h * 0.5f, caret_x + 1.0f, caret_y + caret_h * 0.5f, 1.5f);
        }
    }

    enum { KEY = 100, KEYNAME = 101, LUAKEYS = 102 };
    int last_key_code = 0;
    unsigned long last_key_ms = 0;

    // a mesma tecla pode chegar por #key e por #keyname/luakeys: só a primeira vale
    void handleKeyOnce(int code) {
        const unsigned long now = static_cast<unsigned long>(clock_getsystime());
        if (code == last_key_code && now - last_key_ms < 60) return;
        last_key_code = code;
        last_key_ms = now;
        handleKey(code);
    }

    static std::string atomText(const t_atom& a) {
        if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
        char b[48];
        std::snprintf(b, sizeof(b), "%g", static_cast<double>(a.a_w.w_float));
        return b;
    }

    // nome da tecla (X11) -> código; nomes de um caractere passam direto (maiúsculas com Shift)
    static int nameCode(const std::string& n) {
        static const std::map<std::string, int> names = {
            {"Return", 10}, {"Enter", 10}, {"KP_Enter", 10}, {"Escape", 27}, {"BackSpace", 8},
            {"space", 32}, {"period", '.'}, {"comma", ','}, {"minus", '-'}, {"plus", '+'}, {"equal", '='},
            {"apostrophe", '\''}, {"quotedbl", '"'}, {"slash", '/'}, {"backslash", '\\'}, {"bar", '|'},
            {"semicolon", ';'}, {"colon", ':'}, {"less", '<'}, {"greater", '>'}, {"question", '?'},
            {"exclam", '!'}, {"at", '@'}, {"numbersign", '#'}, {"dollar", '$'}, {"percent", '%'},
            {"ampersand", '&'}, {"asterisk", '*'}, {"parenleft", '('}, {"parenright", ')'},
            {"bracketleft", '['}, {"bracketright", ']'}, {"braceleft", '{'}, {"braceright", '}'},
            {"underscore", '_'}, {"asciitilde", '~'}, {"grave", '`'}, {"asciicircum", '^'},
        };
        auto it = names.find(n);
        if (it != names.end()) return it->second;
        if (n.size() == 1) return static_cast<unsigned char>(n[0]);
        if (n.size() == 4 && n.rfind("KP_", 0) == 0) return static_cast<unsigned char>(n[3]);
        return 0;
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (!editing || keymon_on) return;
        if (id == KEY) {                                    // #key: código (o espaço chega assim)
            if (argc < 1 || argv[0].a_type != A_FLOAT) return;
            const int code = static_cast<int>(atom_getfloat(&argv[0]));
            if (code >= 32) handleKeyOnce(code);
        } else if (id == KEYNAME || id == LUAKEYS) {        // (down name)
            if (argc < 2 || argv[0].a_type != A_FLOAT || atom_getfloat(&argv[0]) == 0.0f) return;
            const std::string name = atomText(argv[1]);
            if (name == "KP_Enter" || name == "Enter") { stopEditing(); return; }   // teclado numérico confirma
            const int code = nameCode(name);
            if (code) handleKeyOnce(code);
        }
    }

    void onBang(int) { output(); }

    void setActive(bool on) {
        if (on == active_) return;
        active_ = on;
        repaint(gramsci::LAYER_MAIN);
    }

    void onFloat(int, float f) {
        if (mark == "cue") {                       // the number of the current cue
            std::string number, rest;
            splitNumber(number, rest);
            float own = 0.0f;
            setActive(isNumber(number, own) ? f == own : f != 0.0f);
            return;
        }
        t_atom a;
        SETFLOAT(&a, f);
        showValue(a);
    }

    void onSymbol(int, t_symbol* s) {
        if (!s || !s->s_name) return;
        t_atom a;
        SETSYMBOL(&a, s);
        showValue(a);
    }

    void onList(int, int argc, t_atom* argv) {
        if (argc == 1) showValue(argv[0]);
        else if (argc > 1) {
            text = gramsci::atomsToText(argc, argv);
            layoutBalloon();
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;
        if (sel == "click") mousePressed(width() * 0.5f, height() * 0.5f, 1, 0);   // same as a click
        else if (sel == "dblclick") mousePressed(width() * 0.5f, height() * 0.5f, 1, 4);   // a double click

        else if (sel == "edit") startEditing();
        else if (sel == "open") openUrl();
        else if (sel == "active") setActive(argc > 0 && atom_getfloat(argv) != 0.0f);
        else if (!mark.empty() && sel == "color") { setFill(gramsci::atomsToText(argc, argv)); repaint(gramsci::LAYER_MAIN); }
        else if (sel == "fonts") listFonts(gramsci::atomsToText(argc, argv));
        else if (setParam(sel == "set" ? "text" : sel, argc, argv)) {
            layoutBalloon();
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // o estado é uma sequência de palavras: a quebra de linha vira <br> (e volta como \n ao restaurar)
    static std::string flatForState(const std::string& in) {
        std::string out;
        for (char c : in) out += c == '\n' ? std::string("<br>") : std::string(1, c);
        return out;
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "text") {
            std::string next = gramsci::atomsToText(argc, argv);
            if (restoringState()) {                 // <br> gravado volta como quebra de linha
                std::string decoded;
                for (size_t i = 0; i < next.size();) {
                    if (next.compare(i, 4, "<br>") == 0) { decoded += '\n'; i += 4; }
                    else decoded += next[i++];
                }
                next = decoded;
            }
            text = next;
            return true;
        }
        if (sel == "fill") { setFill(gramsci::atomsToText(argc, argv)); return true; }
        if (sel == "ink") { setInkName(gramsci::atomsToText(argc, argv)); return true; }
        if (sel == "markbox") { box_ = argc > 0 && atom_getfloat(argv) != 0.0f; return true; }
        if (sel == "title") { title = gramsci::atomsToText(argc, argv); return true; }
        if (sel == "balloontext" || sel == "balloontitle") {      // as stored in the patch file
            std::vector<std::string> words;
            for (int i = 0; i < argc; ++i) words.push_back(gramsci::AtomValue::fromAtom(argv[i]).raw);
            (sel == "balloontext" ? text : title) = gramsci::balloon::decode(words);
            return true;
        }
        if (sel == "balloonfix") {            // token, then the label of the button; nothing: no button
            fix_token = argc >= 1 ? gramsci::AtomValue::fromAtom(argv[0]).raw : "";
            std::vector<std::string> words;
            for (int i = 1; i < argc; ++i) words.push_back(gramsci::AtomValue::fromAtom(argv[i]).raw);
            fix_label = words.empty() ? "Apply fix" : gramsci::balloon::decode(words);
            return true;
        }
        if (sel == "fixed") {
            if (!restoringState()) beginEdit();
            fixed = argc >= 1 && atom_getfloat(argv) != 0.0f;
            if (!restoringState() && fixed) collapsed = false;
            return true;
        }
        if (sel == "balloon") {
            static const char* const kinds[] = {"", "note", "tip", "warning", "error", "fixed"};
            std::string next;
            if (argc >= 1 && argv[0].a_type == A_FLOAT) next = kinds[std::clamp(static_cast<int>(argv[0].a_w.w_float), 0, 5)];
            else if (argc >= 1) next = balloonKind(atom_getsymbol(argv)->s_name);
            if (next == balloon) return true;
            if (balloon.empty()) {           // a label turns into a balloon
                balloon_w = std::max(220.0f, static_cast<float>(width()));
                if (!restoringState()) setKeep(true);
            }
            balloon = next;
            if (!balloon.empty()) { mark.clear(); is_tag = is_tree = false; }
            if (balloon.empty()) setSize(std::max(48.0f, labelWidth() + 16.0f), std::max(20.0f, font_size + 8.0f));
            return true;
        }
        if (sel == "format") { format_str = gramsci::atomsToText(argc, argv); return true; }
        if (sel == "font") {
            font_name = gramsci::atomsToText(argc, argv);
            useFont();
            return true;
        }
        if (sel == "fontfamily") {          // properties panel: position in the list (0 = default) or a name
            if (argc == 1 && argv[0].a_type == A_FLOAT) {
                if (families_.empty()) families_ = gramsci::fonts::families();
                const int i = static_cast<int>(atom_getfloat(argv));
                if (i == 0) font_name.clear();
                else if (i > 0 && i <= static_cast<int>(families_.size())) font_name = families_[static_cast<size_t>(i - 1)];
                else return false;
            } else {
                font_name = gramsci::atomsToText(argc, argv);
            }
            useFont();
            return true;
        }
        if (sel == "fontstyle") {           // a name, or a position in the panel's list
            if (argc == 1 && argv[0].a_type == A_FLOAT) {
                const auto choices = styleChoices();
                const int i = static_cast<int>(atom_getfloat(argv));
                if (i < 0 || i >= static_cast<int>(choices.size())) return false;
                font_style = choices[static_cast<size_t>(i)];
            } else {
                font_style = gramsci::atomsToText(argc, argv);
            }
            useFont();
            return true;
        }
        if (sel == "url") {
            const std::string next = gramsci::atomsToText(argc, argv);
            if (next != url) is_link = !next.empty();
            // a label that shows an address follows the new one; any other label stays
            if (!next.empty() && !restoringState() && (isUrl(text) || (!url.empty() && text == url))) text = next;
            url = next;
            return true;
        }
        if (sel == "tag" && restoringState()) { tag_kind = gramsci::atomsToText(argc, argv); return true; }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        const bool none = argv[0].a_type == A_SYMBOL && std::string(atom_getsymbol(&argv[0])->s_name) == "none";
        if (sel == "collapsed") collapsed = (v != 0.0f);
        else if (sel == "tail") {
            static const char* const tails[] = {"left", "right", "up", "down", "none"};
            if (argv[0].a_type == A_FLOAT) tail = tails[std::clamp(static_cast<int>(v), 0, 4)];
            else tail = tailName(atom_getsymbol(argv)->s_name, tail);
        } else if (sel == "link") is_link = (v != 0.0f);
        else if (sel == "send") send_name = (argv[0].a_type == A_SYMBOL) ? atom_getsymbol(&argv[0])->s_name : "";
        else if (sel == "sendval") send_value_text = gramsci::atomsToText(argc, argv);
        else if (sel == "symbolout") symbol_out = (v != 0.0f);
        else if (sel == "editable") editable = (v != 0.0f);
        else if (sel == "wordmark") wordmark = (v != 0.0f);
        else if (sel == "align") {
            static const char* const kAlign[] = {"left", "center", "right"};
            const int cur = align == "center" ? 1 : align == "right" ? 2 : 0;
            align = kAlign[gramsci::choiceIndex(argc, argv, {"left", "center", "right"}, cur)];
        } else if (sel == "fontsize") font_size = std::clamp(v, 6.0f, 200.0f);
        else if (sel == "radius") corner_radius = std::max(0.0f, v);
        else if (sel == "dark") {
            clearThemeName();
            setTheme(v != 0.0f);
        }
        else if (sel == "color" || sel == "textcolor") c_text = Color::fromParam(argc, argv, c_text);
        else if (sel == "linkcolor") c_link = Color::fromParam(argc, argv, c_link);
        else if (sel == "showbg") {
            if (mark.empty()) show_bg = (v != 0.0f);
            else if (!restoringState()) box_ = (v != 0.0f);      // saved as markbox
        }
        else if (sel == "showborder") show_border = (v != 0.0f);
        else if (sel == "bg") {
            if (mark.empty()) show_bg = !none;
            else if (!restoringState()) box_ = !none;
            if (!none) c_bg = Color::fromParam(argc, argv, c_bg);
        } else if (sel == "mode") {
            // a name, or a position in the list of the properties panel (as saved with the patch)
            static const char* const modes[] = {"label", "balloon", "tag", "tree", "number", "section", "cue", "key", "mouse"};
            std::string mv = lowerStr(gramsci::atomsToText(argc, argv));
            if (argv[0].a_type == A_FLOAT) mv = modes[std::clamp(static_cast<int>(v), 0, 7)];
            else if (!isMark(mv) && mv != "balloon" && mv != "tag" && mv != "tree") mv = "label";
            setMode(mv);
            return true;
        } else if (sel == "number" || sel == "section" || sel == "cue" || sel == "key" || sel == "mouse") {
            if (v != 0.0f) setMode(sel);
            else if (mark == sel) setMode("label");
            return true;
        } else if (sel == "tag") {
            if (restoringState()) {          // the saved mode says which one is on; only the style here
                tag_kind = gramsci::atomsToText(argc, argv);
                return true;
            }
            const std::string tv = argc >= 1 ? gramsci::atomsToText(argc, argv) : "1";
            if (tv == "0" || tv == "off" || tv == "false") {
                is_tag = false;
            } else {
                is_tag = true; is_tree = false; balloon.clear(); mark.clear();
                tag_kind = (tv == "1" || tv == "on" || tv == "true") ? "" : tv;
                float autoW = 48.0f, autoH = 20.0f;
                measureTagTree(autoW, autoH);
                setSize(autoW, autoH);
            }
            return true;
        } else if (sel == "tree") {
            const bool on = argc < 1 || (argv[0].a_type == A_FLOAT ? atom_getfloat(argv) != 0.0f : (std::string(atom_getsymbol(argv)->s_name) != "0" && std::string(atom_getsymbol(argv)->s_name) != "off"));
            is_tree = on;
            if (is_tree) {
                is_tag = false; balloon.clear(); mark.clear();
                float autoW = 48.0f, autoH = 20.0f;
                measureTagTree(autoW, autoH);
                setSize(autoW, autoH);
            }
            return true;
        } else if (sel == "vertical") {
            tree_vertical = (v != 0.0f);
            if (is_tree) {
                float autoW = 48.0f, autoH = 20.0f;
                measureTagTree(autoW, autoH);
                setSize(autoW, autoH);
            }
        } else if (sel == "border") {
            show_border = !none;
            if (!none) c_border = Color::fromParam(argc, argv, c_border);
        } else return false;
        return true;
    }

    // The panel's lists depend on the fonts of the machine: the patch keeps the names
    bool savesProperty(const std::string& method) const {
        if (!balloon.empty() && (method == "text" || method == "title")) return false;   // saveState() keeps them
        if (method == "fill" || method == "ink") return false;              // saveState(), only when chosen
        return method != "fontfamily" && method != "fontstyle";
    }
    void savePreset(StateWriter& w) { w.msg("text", Atoms().s(text)); }  // the label; fonts are appearance
    void presetOutput() {                      // a bang would act as a click: only the text is sent
        if (symbol_out) outletSymbol(0, gensym(text.c_str()));
    }
    void saveState(StateWriter& w) {
        if (!balloon.empty()) {
            auto words = [&](const char* selector, const std::string& value) {
                Atoms a;
                for (const auto& e : gramsci::balloon::encode(value)) a.s(e);
                w.msg(selector, a);
            };
            words("balloontext", text);
            words("balloontitle", title);
            if (!fix_token.empty()) {
                Atoms a;
                a.s(fix_token);
                for (const auto& e : gramsci::balloon::encode(fix_label)) a.s(e);
                w.msg("balloonfix", a);
                w.msg("fixed", {fixed ? 1.0f : 0.0f});
            }
        }
        if (!fill_.empty()) w.msg("fill", Atoms().s(fill_));
        if (!ink_.empty()) w.msg("ink", Atoms().s(ink_));
        if (box_ && !mark.empty()) w.msg("markbox", {1.0f});
        w.msg("font", Atoms().words(font_name.empty() ? "default" : font_name));
        if (!font_style.empty()) w.msg("fontstyle", Atoms().words(font_style));
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Text");
        b.addText("Text", "text", flatForState(text).c_str());
        b.addText("Format", "format", format_str.c_str());
        const int cur = align == "center" ? 1 : align == "right" ? 2 : 0;
        b.addCombo("Alignment", "align", cur, {"left", "center", "right"});
        b.addBool("Red \"gr.\" in names", "wordmark", wordmark);
        if (canUseFonts()) {
            families_ = gramsci::fonts::families();
            std::vector<const char*> names = {"(default)"};
            int current = 0;
            for (const auto& f : families_) {
                names.push_back(f.c_str());
                if (font_ && gramsci::fonts::key(f) == gramsci::fonts::key(font_->face().family))
                    current = static_cast<int>(names.size()) - 1;
            }
            b.addCombo("Font", "fontfamily", current, names);
            const auto styles = styleChoices();
            std::vector<const char*> choices;
            for (const auto& s : styles) choices.push_back(s.c_str());
            b.addCombo("Font style", "fontstyle", std::max(0, styleIndex(styles)), choices);
        }
        b.addFloat("Font size", "fontsize", font_size, 6.0f, 200.0f);
        b.addBool("Click sends text", "symbolout", symbol_out);
        b.addBool("Click edits text", "editable", editable);
        b.addText("Click sends to", "send", send_name.c_str());
        b.addText("Click value", "sendval", send_value_text.c_str());

        b.section("Mode");
        const std::vector<const char*> modes = {"label", "balloon", "tag", "tree", "number", "section", "cue", "key", "mouse"};
        int mode_idx = 0;
        for (size_t i = 0; i < modes.size(); ++i)
            if (modeName() == modes[i]) mode_idx = static_cast<int>(i);
        b.addCombo("Mode", "mode", mode_idx, modes);
        b.addColor("Mark color", "fill", fillColor().toHex().c_str());
        b.addText("Canvas text (auto, dark, light, color)", "ink", ink_.c_str());
        b.addText("Tag style", "tag", tag_kind.c_str());
        b.addBool("Vertical tree", "vertical", tree_vertical);

        b.section("Balloon");
        const int kind = balloon == "note" ? 1 : balloon == "tip" ? 2 : balloon == "warning" ? 3 : balloon == "error" ? 4
                         : balloon == "fixed" ? 5 : 0;
        b.addCombo("Balloon", "balloon", kind, {"off", "note", "tip", "warning", "error", "fixed"});
        b.addText("Title", "title", title.c_str());
        b.addBool("Folded", "collapsed", collapsed);
        const int side = tail == "right" ? 1 : tail == "up" ? 2 : tail == "down" ? 3 : tail == "none" ? 4 : 0;
        b.addCombo("Pointer", "tail", side, {"left", "right", "up", "down", "none"});

        b.section("Link");
        b.addText("URL", "url", url.c_str());
        b.addBool("Clickable link", "link", is_link);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Text color", "color", c_text.toHex().c_str());
        b.addColor("Link color", "linkcolor", c_link.toHex().c_str());
        b.addBool("Background", "showbg", mark.empty() ? show_bg : box_);
        b.addColor("Background color", "bg", c_bg.toHex().c_str());
        b.addBool("Border", "showborder", show_border);
        b.addColor("Border color", "border", c_border.toHex().c_str());
        b.addFloat("Corner radius", "radius", corner_radius, 0.0f, 100.0f);
    }

    // The Vanilla dialog shows text fields without the characters Pd reads as syntax: confirming it
    // unchanged must not remove them from a balloon
    static std::string asShownInDialog(const std::string& s) {
        std::string words, out;
        for (char c : s) words += std::strchr("~^`{}\\\"$[];,\n", c) ? ' ' : c;
        for (const auto& w : gramsci::balloon::splitText(words)) out += (out.empty() ? "" : " ") + w;
        return out;
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string name = method;
        if (!balloon.empty() && (name == "text" || name == "title") &&
            asShownInDialog(gramsci::atomsToText(argc, argv)) == asShownInDialog(name == "text" ? text : title))
            return;
        if (setParam(method, argc, argv)) {
            layoutBalloon();
            repaint(gramsci::LAYER_ALL);
        }
    }
};

extern "C" void setup_gr0x2etext(void) {
    PxText::registerClass("gr.text");
}
