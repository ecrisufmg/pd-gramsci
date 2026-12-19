/**
 * @file ctl.cpp
 * @brief gr.ctl - rows of described messages and controls
 *
 *   add <description> : <message> [| <message> ...]          a message: click the row to send it
 *   add <description> : <control> : <message>                a control that sends the message
 *       toggle [v]          slider <min> <max> [v]     rslider <min> <max> [lo hi]
 *       number [v [<min> <max>]]      bang      radio <a> <b> ...      menu <a> <b> ...
 *   The rows are three columns: description, value (the control; a trigger in a message row) and message.
 *   Views ("view full|two|one", or the button in the header): all three, without the message, or the value
 *   alone. "header 0" removes the header, "title <words>" names it. A control without a message
 *   ("add gain : slider 0 127 :") sends $1 (rslider: $1 $2). Number boxes are edited as in gr.numbox.
 *
 * In the message, the syntax of gr.m:
 *   $1 $2 ...   the arguments: the value of the control ($1; for radio and menu also the label, $2), or what
 *               the list "<n> <a> <b> ..." (or "send <n> ...") carries to row n.   $a  all of them.
 *   #$0         the number of the patch.   #$1 #$2 ... and #@name  the arguments of the abstraction.
 *   ,           another message ("|" in "add").   ; name ...  to a receiver ("-> name ..." in "add").
 *   Without $1 ... or $a, the arguments go at the end of the message. In a message box write \$1 (not $a).
 *
 *   set <n> <row as in add>, remove <n>, clear
 *   float / index <n>   send row n        list <n> [args], send <n> [args]   row n with arguments        bang   send the last one again
 *   value <n> <v>       change the value of row n and send      setvalue <n> <v>   no output
 *
 * Edit mode: the lock in the header ("lock 0" / "unlock"). A click types in a row; drag it to move it ("move <from>
 * <to>") or onto a tab to send it there; "+" inserts a row below, "x" removes it; a click on a trigger chooses its
 * icon. "icon <name>" or @icon sets the icon of the triggers (bang), "desc : icon <name> : msg" and
 * "bang <name>" that of one row. In the editor Return confirms, Escape cancels, Up / Down go to the row above or
 * below (Down on the last one starts a new row), an emptied row is removed. "edit <n>" types in row n.
 *
 * Tabs: "tabs <a> <b> ..." or "addtab <title>", "tabname <n> <title>", "removetab <n>", "tab <n>" (shows it, no
 * output). Row messages act on the tab shown. With the lock open the tab bar adds, removes, moves and renames.
 * "heading <words>" (or @heading) is a general title under the header.
 *
 * A message that asks for arguments ($1 $2 $a) and has no control gets a list field in the value column: a click on
 * it sends (with fewer values than asked for it turns red), the pencil opens it to type the values; typing only keeps
 * them. "desc : list <values> : msg" gives it initial values.
 * "<n> set <values>" changes the values of row n (field or control) without sending.
 * "add --" is a divider, "add -- <title>" a titled one; dividers are not counted in the row numbers.
 *
 * Grid: "grid <cols> <rows>" makes blocks, each with its own rows, tabs and title; "span <block> <w> <h>" gives a
 * block several cells; blocks fill the grid in order. "to <block> <message>" acts on a block (without it, block 0).
 * With the lock open the lines between blocks and between the columns of a block are dragged (double click on a
 * column line: automatic width again). "colweights", "rowextra" and "splits" set the same by message.
 *
 * A row that sends flashes, and the last one sent in the whole object keeps a faint mark (a dot on its tab when that
 * tab is not shown).
 *
 * Outlet 0: the messages of the row. Outlet 1: the row (from 0); "tab <n>" when a tab is clicked. Rows and values are saved with the patch.
 */

#include "gramsci.hpp"
#include "gr_controls.h"
#include "gr_dollar.h"
#include "gr_keymon.h"
#include "gr_numedit.h"
#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

struct CtlTypes {
    enum Kind { Message, Toggle, Slider, Knob, Number, Bang, Radio, Menu, RSlider, List, Divider, ColorPicker };

    struct Row {
        std::string text;
        Kind kind = Message;
        float value = 0, value2 = 0, min = 0, max = 100;     // value2: the upper end of a range
        float cp_h = 0.0f, cp_s = 0.7f, cp_b = 0.9f;         // ColorPicker HSB (0..1)
        int cp_part = 0;                                     // 1: SV box, 2: Hue bar
        std::vector<std::string> options;
        std::vector<t_atom> spec, msg;      // as written; "|" separates messages sent in turn
        std::vector<t_atom> args;           // of a list field
        bool last = false;                  // the last one sent in the whole object: it keeps a mark
    };

    // tabs: each has its rows and a title
    struct Page {
        std::string title;
        std::vector<Row> rows;
    };

    // one block of the grid. The object works on the data of one block at a time (see activate()).
    struct Block {
        std::vector<Row> rows;              // of the tab shown
        std::vector<Page> pages = std::vector<Page>(1);
        int page = 0;
        std::string tile_title;
        int sw = 1, sh = 1, col = 0, row = 0;          // size in grid cells, and the cell it fell in
        int tview = 0;                                 // a view of its own (0: that of the object)
        float split_desc = -1.0f, split_ctl = -1.0f;   // widths of the first two columns (-1: by the content)
        int current = -1, lit = -1, bad = -1;
        float x0 = 0, y0 = 0, w0 = 0, h0 = 0;          // where it is in the object
    };
};

class GrCtl : public gramsci::Object<GrCtl>, public CtlTypes, public CtlTypes::Block {
public:
    static constexpr bool keepsByDefault() { return true; }
    enum { KEY = 102, KEYNAME = 103 };

    // the number box being dragged or typed in
    gramsci::NumEdit num;
    int num_row = -1, num_part = 0;
    bool num_typing = false, num_moved = false;
    float last_y = 0;
    bool shift_key = false, alt_key = false, command_key = false;    // as told by #keyname
    int grabbed = 0;                          // rslider: 0 low, 1 high, 2 both
    float grab_at = 0, grab_lo = 0, grab_hi = 0;

    // the grid: `at` is the block whose data is in the members of Block; its slot in `blocks` is empty
    std::vector<CtlTypes::Block> blocks = std::vector<CtlTypes::Block>(1);
    int at = 0, ui_tile = 0, press_tile = 0;           // ui_tile: the block of the editor, menu or drag
    int grid_cols = 1, grid_rows = 1, used_rows = 1;
    std::vector<float> weights, extra;                 // of the grid columns (share) and rows (added pixels)
    bool auto_width = true, view_set = false;
    enum Split { NoSplit, SplitDesc, SplitCtl, SplitCol, SplitRow };
    Split split = NoSplit;
    int split_index = 0;
    float split_from = 0, split_a = 0, split_b = 0;

    // in-place editing of one row
    int edit_row = -1, press_row = -1;
    std::string buffer;
    size_t caret = 0, sel_anchor = 0, edit_scroll_from = 0;
    bool edit_dragging = false, keymon_on = false;
    double press_time = 0.0;
    t_clock* key_clock = nullptr;
    static constexpr float kNumber = 60.0f;
    static constexpr float kHeadingSize = 10.0f, kRow = 22.0f, kPad = 3.0f, kSize = 9.0f, kItem = 17.0f, kLead = 16.0f;

    int menu_row = -1, drag_row = -1;
    bool auto_height = true, grown = false;
    // the view: how many columns are shown, and the header (with the button that changes the view)
    static constexpr float kHeaderH = 17.0f;
    enum View { OneColumn = 1, TwoColumns = 2, Full = 3 };
    int view = Full;
    bool header = true;
    std::string title = "gr.ctl";
    float full_w = 260.0f;                    // the width of the full view; the others fit their content
    std::string heading;                      // a general title under the header
    static constexpr float kHeadingH = 17.0f, kTabsH = 18.0f;
    float last_top = 0.0f;                    // what was above the rows at the last fit
    enum EditWhat { EditRow, EditHeading, EditTitle, EditTab, EditList };
    EditWhat edit_what = EditRow;
    int move_tab = -1, drop_tab = -1;         // the tab being dragged; the tab a dragged row is over
    int doomed = -1;                          // a tab with rows: its "x" removes it at the second click
    bool tab_moved = false, tab_was_shown = false;
    float press_x = 0.0f;

    // edit mode: the lock open. Rows and tabs are moved, removed, inserted and typed.
    static constexpr float kGrip = 10.0f, kTools = 34.0f;
    bool unlocked = false;
    int move_row = -1;                        // the row being dragged
    bool row_moved = false;
    float press_y = 0.0f;
    std::string icon = "bang";                // of the triggers; a row may have its own
    bool picking = false;                     // the popup of the menu is the icon picker
    float drag_value = 0, box_h = 0, row_h = 0;
    int own_w = 0, own_h = 0;
    gramsci::Color c_bg, c_line, c_dim, c_pop, c_header;
    gramsci::controls::Ink ink;
    t_clock* flash = nullptr;

    ~GrCtl() {
        if (typing == this) typing = nullptr;
        if (keymon_on) gr_keymon::stop();
        keymon_on = false;
        if (key_clock) clock_free(key_clock);
        if (flash) clock_free(flash);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        ink = gramsci::controls::inkFrom(t);
        ink.well = t.surface;                 // the body is the well, as in the objects with a header
        c_bg = t.well;
        c_header = t.surface;
        c_pop = t.surface2;
        c_line = t.grid;
        c_dim = t.textDim;
    }

    void setup(const gramsci::ArgParser& parser) {
        view = viewCode(parser.getText("view", "full"), Full);
        header = parser.getBool("header", true);
        title = parser.getText("title", "gr.ctl");
        const std::string wanted = parser.getText("icon", "bang");
        if (iconIndex(wanted) >= 0) icon = wanted;
        const float w = parser.getFloat("width w", 260.0f);
        auto_height = !parser.has("height h");
        ink = gramsci::controls::inkFrom(gramsci::theme::Theme{});
        useTheme(parser);
        flash = clock_new(this, reinterpret_cast<t_method>(&GrCtl::onFlash));
        full_w = w;
        auto_width = !parser.has("width w");
        view_set = parser.has("view");
        heading = parser.getText("heading", "");
        last_top = above();
        sizeTo(w, parser.getFloat("height h", static_cast<float>(fittedHeight())));
        box_h = static_cast<float>(height());
        layout(static_cast<float>(width()));
        setResizable(true, 24, 20, false);
        createInlets(1);
        createOutlets(2);
        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrCtl::onKeyPoll));
        bindExtra("#key", KEY);
        bindExtra("#keyname", KEYNAME);
    }

    // ------------------------------------------------------------------ editing a row
    static inline GrCtl* typing = nullptr;

    // the row as it is typed: "description : control : message, message"
    static std::string source(const Row& r) {
        if (r.kind == Divider) return r.text.empty() ? std::string("--") : "-- " + r.text;
        std::string out = r.text;
        if (!r.spec.empty()) {
            out += " :";
            for (const auto& a : r.spec) out += " " + word(a);
        }
        const std::string message = messageText(r);
        if (out.empty()) return message;
        return out + " : " + message;
    }

    // words and numbers; "," and "|" separate messages, ":" followed by a space separates the parts
    static Row parseLine(const std::string& line) {
        std::vector<t_atom> atoms;
        std::string w;
        auto push = [&](const std::string& t) {
            t_atom a;
            char* end = nullptr;
            const double v = std::strtod(t.c_str(), &end);
            const bool numeric = !t.empty() && end == t.c_str() + t.size() &&
                                 t.find_first_not_of("0123456789.+-eE") == std::string::npos;
            if (numeric) SETFLOAT(&a, static_cast<t_float>(v));
            else SETSYMBOL(&a, gensym(t.c_str()));
            atoms.push_back(a);
        };
        auto flush = [&] {
            if (!w.empty()) push(w);
            w.clear();
        };
        for (size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            const bool last = i + 1 >= line.size() || line[i + 1] == ' ';
            if (c == ' ' || c == '\t') flush();
            else if (c == ',' || c == '|') { flush(); push("|"); }
            else if (c == ';') {                                    // to a receiver
                flush();
                if (!atoms.empty() && !is(atoms.back(), ":") && !is(atoms.back(), "|")) push("|");
                push("->");
            }
            else if (c == ':' && last) { flush(); push(":"); }
            else w += c;
        }
        flush();
        return makeRow(static_cast<int>(atoms.size()), atoms.data());
    }

    static bool emptyRow(const Row& r) { return r.kind != Divider && r.text.empty() && r.spec.empty() && r.msg.empty(); }

    static std::vector<t_atom> atomsOf(const std::string& line) {
        std::istringstream in(line);
        std::string w;
        std::vector<t_atom> out;
        while (in >> w) {
            t_atom a;
            char* end = nullptr;
            const double v = std::strtod(w.c_str(), &end);
            if (end == w.c_str() + w.size() && w.find_first_not_of("0123456789.+-eE") == std::string::npos)
                SETFLOAT(&a, static_cast<t_float>(v));
            else SETSYMBOL(&a, gensym(w.c_str()));
            out.push_back(a);
        }
        return out;
    }
    static std::string joined(const std::vector<t_atom>& list) {
        std::string out;
        for (const auto& a : list) out += (out.empty() ? "" : " ") + word(a);
        return out;
    }

    // ------------------------------------------------------------------ blocks
    int blockCount() const { return static_cast<int>(blocks.size()); }
    bool gridded() const { return blockCount() > 1 || grid_cols > 1 || grid_rows > 1; }
    void activate(int t) {
        if (t == at || t < 0 || t >= blockCount()) return;
        blocks[static_cast<size_t>(at)] = std::move(static_cast<CtlTypes::Block&>(*this));
        static_cast<CtlTypes::Block&>(*this) = std::move(blocks[static_cast<size_t>(t)]);
        at = t;
    }
    struct With {                             // another block for the length of a scope
        GrCtl& c;
        const int back;
        With(GrCtl& o, int t) : c(o), back(o.at) { c.activate(t); }
        ~With() { c.activate(back); }
    };
    template <class F> void eachBlock(F f) {
        for (int t = 0; t < blockCount(); ++t) {
            With w(*this, t);
            f(t);
        }
    }
    void ensureBlock(int t) {
        if (t >= blockCount()) blocks.resize(static_cast<size_t>(std::min(t, 63) + 1));
    }
    bool blockEmpty(int t) const {
        const CtlTypes::Block& b = t == at ? static_cast<const CtlTypes::Block&>(*this) : blocks[static_cast<size_t>(t)];
        return b.rows.empty() && b.pages.size() < 2 && b.pages[0].title.empty() && b.tile_title.empty();
    }
    int gridArea() const {
        int n = 0;
        for (int t = 0; t < blockCount(); ++t) {
            const CtlTypes::Block& b = t == at ? static_cast<const CtlTypes::Block&>(*this) : blocks[static_cast<size_t>(t)];
            n += std::min(b.sw, grid_cols) * b.sh;
        }
        return n;
    }
    // blocks for every cell: empty ones are added, or taken from the end
    void fillGrid() {
        activate(0);
        while (gridArea() < grid_cols * grid_rows && blockCount() < 64) blocks.push_back(CtlTypes::Block{});
        while (blockCount() > 1 && gridArea() > grid_cols * grid_rows && blockEmpty(blockCount() - 1)) blocks.pop_back();
    }
    void setGrid(int c, int r) {
        leaveAll();
        grid_cols = std::clamp(c, 1, 8);
        grid_rows = std::clamp(r, 1, 8);
        weights.clear();
        extra.clear();
        fillGrid();
        fit();
    }
    void removeBlock(int t) {
        if (blockCount() < 2 || t < 0 || t >= blockCount()) return;
        leaveAll();
        activate(t == 0 ? 1 : 0);
        blocks.erase(blocks.begin() + t);
        if (at > t) --at;
        ui_tile = 0;
        fit();
    }
    void leaveAll() {
        endNumber(true);
        endEdit(true);
        closeMenu();
        num_row = -1;
    }

    // ------------------------------------------------------------------ commands: numbered without the dividers
    int commandCount() const {
        return static_cast<int>(std::count_if(rows.begin(), rows.end(), [](const Row& r) { return r.kind != Divider; }));
    }
    int indexOf(int n) const {                // row of command n, -1 if there is none
        if (n < 0) return -1;
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i].kind != Divider && n-- == 0) return static_cast<int>(i);
        return -1;
    }
    int ordinal(int i) const {
        int n = 0;
        for (int k = 0; k < i && k < static_cast<int>(rows.size()); ++k)
            if (rows[static_cast<size_t>(k)].kind != Divider) ++n;
        return n;
    }

    // ------------------------------------------------------------------ list fields
    static bool takesArgs(const std::vector<t_atom>& msg, int& needed) {
        bool any = false;
        needed = 0;
        for (const auto& a : msg) {
            if (gramsci::dollar::isAll(a)) { any = true; continue; }
            if (a.a_type != A_SYMBOL) continue;
            const char* p = a.a_w.w_symbol->s_name;
            for (size_t i = 0; p[i]; ++i) {
                if (p[i] != '$' || (i && p[i - 1] == '#') || !std::isdigit(static_cast<unsigned char>(p[i + 1]))) continue;
                const int n = std::atoi(p + i + 1);
                if (n > 0) { any = true; needed = std::max(needed, n); }
            }
        }
        return any;
    }

    // takes the keyboard for a text typed in place
    void claimEditor() {
        if (typing && typing != this) {
            GrCtl* other = typing;
            gramsci::StateLock lk(other->stateMutex());
            other->endEdit(true);
            other->endNumber(true);
        }
        endNumber(true);
        endEdit(true);
        closeMenu();
        typing = this;
        ui_tile = at;
    }
    void openEditor(int row, EditWhat what, const std::string& text) {
        edit_row = row;
        edit_what = what;
        buffer = text;
        caret = buffer.size();
        sel_anchor = (what != EditRow && !buffer.empty()) ? 0 : caret;
        edit_scroll_from = 0;
        edit_dragging = false;
        startKeys(true);
        repaint(gramsci::LAYER_ALL);
    }
    void startEdit(int i) {
        if (i < 0 || i >= static_cast<int>(rows.size())) return;
        claimEditor();
        openEditor(i, EditRow, source(rows[static_cast<size_t>(i)]));
    }

    void endEdit(bool keep) {
        if (edit_row < 0) return;
        With w(*this, ui_tile);
        const int i = edit_row;
        const EditWhat what = edit_what;
        edit_row = -1;
        edit_what = EditRow;
        if (typing == this) typing = nullptr;
        stopKeys();
        const bool there = i >= 0 && i < static_cast<int>(rows.size());
        if (what == EditHeading || what == EditTitle || what == EditTab) {
            std::string& t = what == EditHeading ? heading : what == EditTitle ? tile_title : pages[static_cast<size_t>(page)].title;
            if (keep && buffer != t) {
                beginEdit();
                t = buffer;
            }
        } else if (what == EditList) {                 // the values are kept; only a click sends them
            if (keep && there && buffer != joined(rows[static_cast<size_t>(i)].args)) {
                beginEdit();
                rows[static_cast<size_t>(i)].args = atomsOf(buffer);
                bad = -1;
            }
        } else if (there) {
            Row& old = rows[static_cast<size_t>(i)];
            if (keep && buffer != source(old)) {
                Row next = parseLine(buffer);
                // a control written the same way keeps its current value
                if (next.kind == old.kind && !old.spec.empty() && messageText(next) != "" &&
                    specText(next) == specText(old))
                    { next.value = old.value; next.value2 = old.value2; next.args = old.args; }
                beginEdit();
                old = next;
                current = lit = -1;
            }
            if (emptyRow(rows[static_cast<size_t>(i)])) rows.erase(rows.begin() + i);
        }
        fit();
    }

    // "bang" (drawn as Pd's) and the Lucide icons the library carries
    static const std::vector<const char*>& iconNames() {
        static const std::vector<const char*> names = {
            "bang", "play", "square", "pause", "circle", "dot", "power", "eye",
            "check", "x", "plus", "minus", "repeat", "repeat-1", "repeat-2", "rotate-ccw",
            "rewind", "fast-forward", "skip-back", "skip-forward", "arrow-up", "arrow-down", "move-right", "log-out",
            "volume-2", "volume-x", "mic", "mic-off", "music", "audio-waveform", "activity", "gauge",
            "sun", "moon", "eye-off", "lock", "lock-open", "star", "focus",
            "folder", "file", "save", "download", "upload", "trash-2", "search", "settings",
            "list", "menu", "network", "asterisk"};
        return names;
    }
    static constexpr int kIconCols = 8;
    static constexpr float kCell = 18.0f;
    static int iconIndex(const std::string& n) {
        const auto& all = iconNames();
        for (size_t i = 0; i < all.size(); ++i)
            if (n == all[i]) return static_cast<int>(i);
        return -1;
    }
    // rows with a trigger: a message ("icon <name>" gives its own) and a bang ("bang <name>")
    static bool hasTrigger(const Row& r) { return r.kind == Message || r.kind == Bang; }
    static bool explicitList(const Row& r) { return r.kind == List && !r.spec.empty() && word(r.spec[0]) == "list"; }
    std::string iconOf(const Row& r) const {
        if (r.spec.size() > 1 && !explicitList(r)) {
            const std::string own = word(r.spec[1]);
            if (iconIndex(own) >= 0) return own;
        }
        return icon;
    }
    void setRowIcon(Row& r, const std::string& name) const {
        t_atom a, b;
        SETSYMBOL(&a, gensym(r.kind == Bang ? "bang" : "icon"));
        SETSYMBOL(&b, gensym(name.c_str()));
        r.spec = {a};
        if (name != icon) r.spec.push_back(b);
        else if (r.kind == Message || r.kind == List) r.spec.clear();
    }

    // ------------------------------------------------------------------ edit mode
    float gripW() const { return unlocked ? kGrip : 0.0f; }
    float toolsW() const { return unlocked ? kTools : 0.0f; }
    void setLocked(bool locked) {
        if (unlocked == !locked) return;
        endNumber(true);
        endEdit(true);
        closeMenu();
        unlocked = !locked;
        fit();
    }
    void rowsChanged() {
        endNumber(false);
        num_row = -1;
        closeMenu();
        beginEdit();
    }
    void removeRow(int i) {
        rowsChanged();
        rows.erase(rows.begin() + i);
        current = lit = -1;
        fit();
    }
    // a new row at `at`, typed at once; leaving it empty takes it away again
    void insertRow(int at) {
        rowsChanged();
        rows.insert(rows.begin() + at, Row{});
        current = lit = -1;
        fit();
        startEdit(at);
    }
    void moveRow(int from, int to) {
        const int n = static_cast<int>(rows.size());
        if (from < 0 || from >= n) return;
        to = std::clamp(to, 0, n - 1);
        if (to == from) return;
        rowsChanged();
        const Row r = rows[static_cast<size_t>(from)];
        rows.erase(rows.begin() + from);
        rows.insert(rows.begin() + to, r);
        current = lit = -1;
        fit();
    }

    // ------------------------------------------------------------------ tabs
    int tabCount() const { return static_cast<int>(pages.size()); }
    const std::vector<Row>& rowsOf(int p) const { return p == page ? rows : pages[static_cast<size_t>(p)].rows; }
    template <class F> void everyRow(F f) const {
        for (int p = 0; p < tabCount(); ++p)
            for (const auto& r : rowsOf(p)) f(r);
    }
    static float dividerH(const Row& r) { return r.text.empty() ? 8.0f : 16.0f; }
    static float pageHeight(const std::vector<Row>& list) {
        float h = 0.0f;
        for (const auto& r : list) h += r.kind == Divider ? dividerH(r) : (r.kind == ColorPicker ? kRow * 3.0f : kRow);
        return std::max(h, kRow);
    }
    int fullestPage() const {
        int best = 0;
        for (int p = 1; p < tabCount(); ++p)
            if (pageHeight(rowsOf(p)) > pageHeight(rowsOf(best))) best = p;
        return best;
    }
    std::string tabName(int p) const {
        const std::string& t = pages[static_cast<size_t>(p)].title;
        return t.empty() ? std::to_string(p) : t;
    }
    float tabNatural(int p) const { return textWidth(tabName(p), kSize) + 14.0f + (unlocked && p == page ? 13.0f : 0.0f); }
    float tabsNatural() const {
        float w = unlocked ? 18.0f : 0.0f;
        for (int p = 0; p < tabCount(); ++p) w += tabNatural(p);
        return w;
    }
    struct Span { float x, w; };
    std::vector<Span> tabSpans() const {
        const float room = w0 - 8.0f - (unlocked ? 18.0f : 0.0f);
        const float sum = tabsNatural() - (unlocked ? 18.0f : 0.0f);
        const float scale = sum > room ? room / sum : 1.0f;
        std::vector<Span> out;
        float x = 4.0f;
        for (int p = 0; p < tabCount(); ++p) {
            out.push_back({x, tabNatural(p) * scale});
            x += out.back().w;
        }
        return out;
    }
    int tabAt(float x) const {
        const auto spans = tabSpans();
        for (size_t p = 0; p < spans.size(); ++p)
            if (x >= spans[p].x && x < spans[p].x + spans[p].w) return static_cast<int>(p);
        return -1;
    }
    float headingH() const { return !heading.empty() || unlocked ? kHeadingH : 0.0f; }   // of the object
    float gridTop() const { return headerH() + headingH(); }
    float titleH() const { return !tile_title.empty() || (unlocked && gridded()) ? kHeadingH : 0.0f; }
    float tabsH() const { return tabCount() > 1 || unlocked ? kTabsH : 0.0f; }
    float topH() const { return titleH() + tabsH(); }                                     // in the block
    int viewNow() const { return tview ? tview : objectView(); }
    int objectView() const { return view_set || !gridded() ? view : TwoColumns; }

    void stash() {
        pages[static_cast<size_t>(page)].rows = std::move(rows);
        rows.clear();
    }
    void unstash(int p) {
        page = p;
        rows = std::move(pages[static_cast<size_t>(p)].rows);
        pages[static_cast<size_t>(p)].rows.clear();
    }
    void leaveRows() {                        // before the rows shown change from under the editors
        endNumber(true);
        endEdit(true);
        closeMenu();
        num_row = -1;
        current = lit = -1;
        doomed = -1;
    }
    void selectPage(int p) {
        p = std::clamp(p, 0, tabCount() - 1);
        if (p == page) return;
        leaveRows();
        stash();
        unstash(p);
        fit();
    }
    void pickPage(int p) {                    // by the mouse: told at the right outlet
        if (p == page) return;
        selectPage(p);
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(at));
        SETFLOAT(&a[1], static_cast<t_float>(page));
        if (gridded()) outletAnything(1, gensym("tab"), 2, a);
        else outletAnything(1, gensym("tab"), 1, a + 1);
    }
    void addPage(const std::string& title) {
        pages.push_back(Page{title, {}});
        selectPage(tabCount() - 1);
        fit();
    }
    void removePage(int p) {
        if (tabCount() < 2 || p < 0 || p >= tabCount()) return;
        leaveRows();
        const int shown = page;
        stash();
        pages.erase(pages.begin() + p);
        unstash(std::clamp(shown > p ? shown - 1 : shown, 0, tabCount() - 1));
        fit();
    }
    void movePage(int from, int to) {
        if (from < 0 || from >= tabCount() || to < 0 || to >= tabCount() || from == to) return;
        leaveRows();
        int shown = page;
        stash();
        const Page moved = pages[static_cast<size_t>(from)];
        pages.erase(pages.begin() + from);
        pages.insert(pages.begin() + to, moved);
        if (shown == from) shown = to;
        else if (from < shown && to >= shown) --shown;
        else if (from > shown && to <= shown) ++shown;
        unstash(shown);
        fit();
    }
    void moveRowToPage(int i, int p) {
        if (p == page || p < 0 || p >= tabCount() || i < 0 || i >= static_cast<int>(rows.size())) return;
        rowsChanged();
        pages[static_cast<size_t>(p)].rows.push_back(rows[static_cast<size_t>(i)]);
        rows.erase(rows.begin() + i);
        current = lit = -1;
        fit();
    }

    static std::string specText(const Row& r) {
        std::string out;
        for (const auto& a : r.spec) out += word(a) + " ";
        return out;
    }

    void newRow() {
        rows.push_back(Row{});
        fit();
        startEdit(static_cast<int>(rows.size()) - 1);
    }

    // a title (general, of the block or of the tab shown), typed where it stands
    void startEditTitle(EditWhat what) {
        claimEditor();
        openEditor(0, what, what == EditHeading ? heading : what == EditTitle ? tile_title : pages[static_cast<size_t>(page)].title);
    }
    void startList(int i) {
        claimEditor();
        openEditor(i, EditList, joined(rows[static_cast<size_t>(i)].args));
    }

    // to the row above or below; below the last one a new row appears
    void moveEdit(int by) {
        if (edit_what != EditRow) return;
        const int i = edit_row;
        const bool fresh = i >= 0 && buffer.find_first_not_of(' ') == std::string::npos;
        const int before = static_cast<int>(rows.size());
        endEdit(true);
        const int n = static_cast<int>(rows.size());
        int to = i + by;
        if (by > 0 && n < before) to = i;           // the row was removed: the next one took its place
        if (to >= n) {
            if (!fresh) newRow();
        } else if (to >= 0 && n) startEdit(to);
    }

    size_t stepLeft(size_t at) const {
        if (!at) return 0;
        --at;
        while (at && (static_cast<unsigned char>(buffer[at]) & 0xC0) == 0x80) --at;
        return at;
    }
    size_t stepRight(size_t at) const {
        if (at >= buffer.size()) return buffer.size();
        ++at;
        while (at < buffer.size() && (static_cast<unsigned char>(buffer[at]) & 0xC0) == 0x80) ++at;
        return at;
    }

    bool hasSel() const { return caret != sel_anchor; }
    size_t selStart() const { return std::min(caret, sel_anchor); }
    size_t selEnd() const { return std::max(caret, sel_anchor); }

    void insert(const std::string& t) {
        if (hasSel()) {
            const size_t s = selStart(), n = selEnd() - s;
            buffer.replace(s, n, t);
            caret = s + t.size();
            sel_anchor = caret;
            return;
        }
        buffer.insert(caret, t);
        caret += t.size();
        sel_anchor = caret;
    }

    static std::string clipboard() {
        std::string out = gr_keymon::clipboardGet();
        for (auto& c : out)
            if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        return out;
    }

    size_t editIndexFromX(float relX) const {
        if (relX <= 0.0f || edit_scroll_from >= buffer.size()) return edit_scroll_from;
        size_t i = edit_scroll_from;
        float prevW = 0.0f;
        while (i < buffer.size()) {
            const size_t next = stepRight(i);
            const float w = textWidth(buffer.substr(edit_scroll_from, next - edit_scroll_from), kSize);
            if (relX < (prevW + w) * 0.5f) return i;
            prevW = w;
            i = next;
        }
        return buffer.size();
    }

    // a character (Unicode), 8, 10, 27, 127 or one of gr_keymon's negative codes
    void key(int code) {
        if (num_typing) return numberKey(code);
        if (edit_row < 0) return;
        using namespace gr_keymon;
        if (code == 10 || code == 13) return endEdit(true);
        if (code == 27) return endEdit(false);
        if (code == Click) return endEdit(true);
        if (code == Up) return moveEdit(-1);
        if (code == Down) return moveEdit(1);
        if (code == SelectAll) { sel_anchor = 0; caret = buffer.size(); }
        else if (code == Copy) {
            if (hasSel()) gr_keymon::clipboardSet(buffer.substr(selStart(), selEnd() - selStart()));
        } else if (code == Cut) {
            if (hasSel()) {
                gr_keymon::clipboardSet(buffer.substr(selStart(), selEnd() - selStart()));
                insert("");
            }
        } else if (code == Paste) insert(clipboard());
        else if (code == ClearLine) { buffer.clear(); caret = sel_anchor = 0; }
        else if (code == 8 || code == 127 || code == ForwardDelete) {
            if (hasSel()) insert("");
            else if (code == ForwardDelete) {
                if (caret < buffer.size()) buffer.erase(caret, stepRight(caret) - caret);
            } else if (caret) {
                const size_t from = stepLeft(caret);
                buffer.erase(from, caret - from);
                caret = sel_anchor = from;
            }
        } else if (code == Left) { caret = hasSel() ? selStart() : stepLeft(caret); sel_anchor = caret; }
        else if (code == Right) { caret = hasSel() ? selEnd() : stepRight(caret); sel_anchor = caret; }
        else if (code == Home) { caret = sel_anchor = 0; }
        else if (code == End) { caret = sel_anchor = buffer.size(); }
        else if (code == ShiftLeft) { caret = stepLeft(caret); }
        else if (code == ShiftRight) { caret = stepRight(caret); }
        else if (code == ShiftHome) { caret = 0; }
        else if (code == ShiftEnd) { caret = buffer.size(); }
        else if (code >= 32) {
            std::string t;
            if (code < 0x80) t += static_cast<char>(code);
            else if (code < 0x800) {
                t += static_cast<char>(0xC0 | (code >> 6));
                t += static_cast<char>(0x80 | (code & 0x3F));
            } else {
                t += static_cast<char>(0xE0 | ((code >> 12) & 0x0F));
                t += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                t += static_cast<char>(0x80 | (code & 0x3F));
            }
            insert(t);
        }
        repaint(gramsci::LAYER_ALL);
    }

    static void onKeyPoll(GrCtl* self) {
        gramsci::StateLock lk(self->stateMutex());
        int code = 0;
        while (self->keymon_on && gr_keymon::pop(code)) self->key(code);
        if (self->keymon_on) clock_delay(self->key_clock, 15.0);
    }

    // where there is no keyboard capture, the keys come from Pd
    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (id == KEYNAME && argc >= 2 && argv[1].a_type == A_SYMBOL) {
            const bool down = atom_getfloat(argv) != 0.0f;
            const std::string n = argv[1].a_w.w_symbol->s_name;
            if (n == "Shift_L" || n == "Shift_R") shift_key = down;
            else if (n == "Alt_L" || n == "Alt_R" || n == "Option_L" || n == "Option_R") alt_key = down;
            else if (n == "Control_L" || n == "Control_R" || n == "Command_L" || n == "Command_R") command_key = down;
            else if (down && !keymon_on && (edit_row >= 0 || num_typing)) {
                static const char* const names[] = {"Left", "Right", "Up", "Down", "Home", "End"};
                for (int k = 0; k < 6; ++k)
                    if (n == names[k]) return key(-1 - k);
            }
        } else if (id == KEY && !keymon_on && argc >= 1 && argv[0].a_type == A_FLOAT && (edit_row >= 0 || num_typing))
            key(static_cast<int>(atom_getfloat(argv)));
    }

    static void onFlash(GrCtl* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->eachBlock([self](int) { self->lit = self->bad = -1; });
        self->repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ size
    void sizeTo(float w, float h) {
        setSize(w, h);
        own_w = width();
        own_h = height();
    }
    void onResized(int w, int h) {
        if (w == own_w && h == own_h) return;       // our own size, echoed back
        closeMenu();
        if (std::abs(h - fittedHeight()) > 1) auto_height = false;
        if (objectView() == Full || gridded()) {
            full_w = static_cast<float>(w);
            auto_width = false;
        }
        box_h = static_cast<float>(h);
        own_w = w;
        own_h = h;
        layout(static_cast<float>(w));
        keepRowHeight();
        repaint(gramsci::LAYER_ALL);
    }

    // blocks go, in order, to the first free cells that hold them
    void place() {
        std::vector<std::vector<bool>> taken;
        used_rows = grid_rows;
        eachBlock([&](int) {
            const int w = std::min(sw, grid_cols);
            for (int r = 0;; ++r) {
                for (int c = 0; c + w <= grid_cols; ++c) {
                    if (static_cast<int>(taken.size()) < r + sh)
                        taken.resize(static_cast<size_t>(r + sh), std::vector<bool>(static_cast<size_t>(grid_cols), false));
                    bool free = true;
                    for (int y = r; y < r + sh; ++y)
                        for (int x = c; x < c + w; ++x) free = free && !taken[static_cast<size_t>(y)][static_cast<size_t>(x)];
                    if (!free) continue;
                    for (int y = r; y < r + sh; ++y)
                        for (int x = c; x < c + w; ++x) taken[static_cast<size_t>(y)][static_cast<size_t>(x)] = true;
                    col = c;
                    row = r;
                    used_rows = std::max(used_rows, r + sh);
                    return;
                }
            }
        });
        weights.resize(static_cast<size_t>(grid_cols), 1.0f);
        extra.resize(static_cast<size_t>(used_rows), 0.0f);
    }

    float blockNeed() const { return topH() + 2.0f * kPad + pageHeight(rowsOf(fullestPage())); }

    // the height the content asks of each grid row
    std::vector<float> rowNeeds() {
        place();
        std::vector<float> need(static_cast<size_t>(used_rows), 2.0f * kPad + kRow);
        for (int pass = 0; pass < 2; ++pass)        // single rows first, then what the taller blocks lack
            eachBlock([&](int) {
                if ((sh == 1) != (pass == 0)) return;
                float have = 0.0f;
                for (int r = row; r < row + sh; ++r) have += need[static_cast<size_t>(r)];
                const float lack = blockNeed() - have;
                if (lack <= 0.0f) return;
                for (int r = row; r < row + sh; ++r) need[static_cast<size_t>(r)] += lack / static_cast<float>(sh);
            });
        return need;
    }

    int fittedHeight() {
        float h = gridTop();
        if (!gridded()) return static_cast<int>(h + blockNeed());
        const auto need = rowNeeds();
        for (size_t r = 0; r < need.size(); ++r) h += std::ceil(need[r]) + extra[r];
        return static_cast<int>(h);
    }

    void layout(float width_now) {
        if (!gridded()) {
            x0 = 0.0f;
            y0 = gridTop();
            w0 = width_now;
            h0 = box_h - gridTop();
            return;
        }
        const auto need = rowNeeds();
        std::vector<float> ys(1, gridTop()), xs(1, 0.0f);
        float fixed = gridTop();
        for (size_t r = 0; r < need.size(); ++r) fixed += std::ceil(need[r]) + extra[r];
        const float surplus = std::max(0.0f, box_h - fixed) / static_cast<float>(need.size());
        for (size_t r = 0; r < need.size(); ++r) ys.push_back(ys.back() + std::ceil(need[r]) + extra[r] + surplus);
        float sum = 0.0f;
        for (float v : weights) sum += v;
        for (float v : weights) xs.push_back(xs.back() + width_now * v / sum);
        eachBlock([&](int) {
            x0 = std::floor(xs[static_cast<size_t>(col)]);
            y0 = ys[static_cast<size_t>(row)];
            w0 = std::floor(xs[static_cast<size_t>(col + std::min(sw, grid_cols))]) - x0;
            h0 = ys[static_cast<size_t>(row + sh)] - y0;
        });
    }

    void fit() {
        closeMenu();
        if (auto_height) box_h = static_cast<float>(fittedHeight());
        else if (!restoringState()) {            // while loading, the given height stands
            if (gridded()) box_h += above() - last_top;
            else {                               // the rows keep their height: the box grows and shrinks
                const auto& list = rowsOf(fullestPage());
                const float unit = row_h > 0.0f ? row_h : kRow;
                float content = 0.0f;
                for (const auto& r : list) content += r.kind == Divider ? dividerH(r) : (r.kind == ColorPicker ? unit * 3.0f : unit);
                box_h = above() + 2.0f * kPad + (list.empty() ? unit : content);
            }
        }
        last_top = above();
        const float w = contentWidth();
        if (gridded() && auto_width) full_w = w;       // what the properties show and save
        if (gridded()) box_h = std::max(box_h, static_cast<float>(fittedHeight()));
        layout(w);
        sizeTo(w, box_h);
        keepRowHeight();
        repaint(gramsci::LAYER_ALL);
    }
    // the height of a row as it is now, so that added rows get the same (0: there is none to copy)
    void keepRowHeight() {
        const auto& list = rowsOf(fullestPage());
        const bool any = std::any_of(list.begin(), list.end(), [](const Row& r) { return r.kind != Divider; });
        row_h = any ? rowHeight() : 0.0f;
    }
    float headerH() const { return header ? kHeaderH : 0.0f; }
    // what lies above the rows: the box grows or shrinks with it when its height was given
    float above() const { return gridTop() + (gridded() ? 0.0f : topH()); }

    // what a block asks across, with its columns as they are
    float blockNatural() {
        const float keep = w0;
        w0 = 4000.0f;
        float w = controlX() + controlWidth() + 8.0f + toolsW();
        if (viewNow() == Full) {
            float msg = 40.0f;
            everyRow([&](const Row& r) { msg = std::max(msg, textWidth(messageText(r), kSize)); });
            w = messageX() + msg + 8.0f + toolsW();
        }
        if (tabsH() > 0.0f) w = std::max(w, tabsNatural() + 8.0f);
        if (!tile_title.empty()) w = std::max(w, textWidth(tile_title, kHeadingSize) + 16.0f);
        w0 = keep;
        return std::ceil(w);
    }
    // a single block in a compact view is as wide as what it shows; so is a grid whose width was not given
    float contentWidth() {
        if (!gridded() ? viewNow() == Full : !auto_width) return full_w;
        float w = 24.0f;
        if (gridded()) {
            place();
            float sum = 0.0f;
            for (float v : weights) sum += v;
            eachBlock([&](int) {
                float share = 0.0f;
                for (int c = col; c < col + std::min(sw, grid_cols); ++c) share += weights[static_cast<size_t>(c)];
                w = std::max(w, blockNatural() * sum / std::max(0.01f, share));
            });
        } else w = std::max(w, blockNatural());
        if (header) w = std::max(w, textWidth(title, 8.5f) + 60.0f);
        if (!heading.empty()) w = std::max(w, textWidth(heading, kHeadingSize) + 16.0f);
        return std::ceil(w);
    }
    static int viewCode(const std::string& n, int fallback) {
        if (n == "full" || n == "3") return Full;
        if (n == "two" || n == "2") return TwoColumns;
        if (n == "one" || n == "1") return OneColumn;
        return fallback;
    }
    int nextView() const { return objectView() == OneColumn ? Full : objectView() - 1; }
    void setView(int v) {
        const bool same = v == objectView();
        view_set = true;
        if (same) {
            view = v;
            return;
        }
        leaveAll();
        view = v;
        fit();
    }
    void setHeader(bool on) {
        if (on == header) return;
        closeMenu();
        header = on;
        fit();
    }
    // a command row: the fixed height in a grid; a single block stretches them to fill its height
    float rowHeight() const {
        if (gridded()) return kRow;
        const auto& list = rowsOf(fullestPage());
        const float n = static_cast<float>(std::count_if(list.begin(), list.end(), [](const Row& r) { return r.kind != Divider; }));
        return kRow + (h0 - topH() - 2.0f * kPad - pageHeight(list)) / std::max(1.0f, n);
    }
    float heightOf(int i) const {
        const Row& r = rows[static_cast<size_t>(i)];
        return r.kind == Divider ? dividerH(r) : (r.kind == ColorPicker ? rowHeight() * 3.0f : rowHeight());
    }
    float rowTop(int i) const {
        float y = topH() + kPad;
        for (int k = 0; k < i && k < static_cast<int>(rows.size()); ++k) y += heightOf(k);
        return y;
    }
    int rowAt(float y) const {                // rows.size(): below the last one
        float top = topH() + kPad;
        for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
            top += heightOf(i);
            if (y < top) return i;
        }
        return static_cast<int>(rows.size());
    }

    // ------------------------------------------------------------------ rows
    static std::string word(const t_atom& a) {
        if (a.a_type == A_FLOAT) {
            char b[32];
            std::snprintf(b, sizeof b, "%g", atom_getfloat(const_cast<t_atom*>(&a)));
            return b;
        }
        return a.a_type == A_SYMBOL ? a.a_w.w_symbol->s_name : "";
    }
    static bool is(const t_atom& a, const char* s) { return a.a_type == A_SYMBOL && a.a_w.w_symbol == gensym(s); }

    static Row makeRow(int argc, const t_atom* argv) {
        Row r;
        if (argc > 0 && is(argv[0], "--")) {      // a divider, with or without a title
            r.kind = Divider;
            for (int i = 1; i < argc; ++i) r.text += (i > 1 ? " " : "") + word(argv[i]);
            return r;
        }
        int first = -1, second = -1;
        for (int i = 0; i < argc; ++i) {
            if (!is(argv[i], ":")) continue;
            if (first < 0) first = i;
            else if (second < 0) second = i;
        }
        for (int i = 0; i < first; ++i) r.text += (i ? " " : "") + word(argv[i]);
        if (second >= 0) {
            r.spec.assign(argv + first + 1, argv + second);
            parseControl(r);
            r.msg.assign(argv + second + 1, argv + argc);
            if (r.msg.empty() && r.kind == List) {
                t_atom a;
                SETSYMBOL(&a, gensym("$a"));
                r.msg.push_back(a);
            } else if (r.msg.empty() && r.kind != Bang && r.kind != Message) {     // the value goes as it is
                auto dollar = [&](const char* n) {
                    t_atom a;
                    SETSYMBOL(&a, gensym(n));
                    r.msg.push_back(a);
                };
                dollar("$1");
                if (r.kind == RSlider) dollar("$2");
            }
        } else r.msg.assign(argv + first + 1, argv + argc);
        int needed = 0;                           // a message that asks for arguments gets a field to type them
        if (r.kind == Message && takesArgs(r.msg, needed)) r.kind = List;
        return r;
    }

    static void rgbToHsb(const gramsci::Color& c, float& h, float& s, float& b) {
        const float r = c.r / 255.0f, g = c.g / 255.0f, bl = c.b / 255.0f;
        const float mx = std::max({r, g, bl}), mn = std::min({r, g, bl}), d = mx - mn;
        b = mx;
        s = (mx > 0.0f) ? (d / mx) : 0.0f;
        if (d <= 0.0f) { h = 0.0f; return; }
        if (mx == r) h = (g - bl) / d + (g < bl ? 6.0f : 0.0f);
        else if (mx == g) h = (bl - r) / d + 2.0f;
        else h = (r - g) / d + 4.0f;
        h /= 6.0f;
    }

    static void parseControl(Row& r) {
        if (r.spec.empty()) return;
        const std::string kind = word(r.spec[0]);
        auto at = [&](size_t i, float fallback) {
            return i < r.spec.size() && r.spec[i].a_type == A_FLOAT ? atom_getfloat(&r.spec[i]) : fallback;
        };
        if (kind == "toggle") { r.kind = Toggle; r.value = at(1, 0); }
        else if (kind == "bang") r.kind = Bang;
        else if (kind == "icon") r.kind = Message;
        else if (kind == "list") {
            r.kind = List;
            r.args.assign(r.spec.begin() + 1, r.spec.end());
        }
        else if (kind == "number") {
            r.kind = Number;
            r.value = at(1, 0);
            r.min = at(2, -1e9f);
            r.max = at(3, 1e9f);
        } else if (kind == "rslider") {
            r.kind = RSlider;
            r.min = at(1, 0);
            r.max = at(2, 100);
            r.value = at(3, r.min);
            r.value2 = at(4, r.max);
        }
        else if (kind == "slider") {
            r.kind = Slider;
            r.min = at(1, 0);
            r.max = at(2, 100);
            r.value = at(3, r.min);
        } else if (kind == "knob") {
            r.kind = Knob;
            r.min = at(1, 0);
            r.max = at(2, 100);
            r.value = at(3, r.min);
        } else if (kind == "radio" || kind == "menu") {
            r.kind = kind == "radio" ? Radio : Menu;
            for (size_t i = 1; i < r.spec.size(); ++i) r.options.push_back(word(r.spec[i]));
        } else if (kind == "colorpicker" || kind == "color") {
            r.kind = ColorPicker;
            if (r.spec.size() >= 2 && r.spec[1].a_type == A_SYMBOL) {
                gramsci::Color c = gramsci::Color::fromParam(static_cast<int>(r.spec.size() - 1), r.spec.data() + 1, gramsci::Color(224, 108, 80));
                rgbToHsb(c, r.cp_h, r.cp_s, r.cp_b);
            } else if (r.spec.size() >= 4) {
                r.cp_h = std::clamp(at(1, 0.0f), 0.0f, 1.0f);
                r.cp_s = std::clamp(at(2, 0.7f), 0.0f, 1.0f);
                r.cp_b = std::clamp(at(3, 0.9f), 0.0f, 1.0f);
            }
        }
    }

    static std::string messageText(const Row& r) {
        std::string out;
        for (size_t i = 0; i < r.msg.size(); ++i) {
            const t_atom& a = r.msg[i];
            if (is(a, "|")) {
                if (!(i + 1 < r.msg.size() && is(r.msg[i + 1], "->"))) out += ",";
            } else if (is(a, "->")) out += out.empty() ? ";" : "; ";
            else out += (out.empty() || out == ";" || out.back() == ' ' ? (out == ";" ? " " : "") : " ") + word(a);
        }
        return out;
    }

    static float within(const Row& r, float v) { return std::clamp(v, std::min(r.min, r.max), std::max(r.min, r.max)); }

    void setRange(Row& r, float lo, float hi) const {
        r.value = within(r, std::min(lo, hi));
        r.value2 = within(r, std::max(lo, hi));
    }

    void setValue(Row& r, float v) const {
        if (r.kind == Toggle) v = v != 0.0f ? 1.0f : 0.0f;
        else if (r.kind == Slider || r.kind == Knob || r.kind == Number || r.kind == RSlider) v = within(r, v);
        else if (r.kind == Radio || r.kind == Menu)
            v = static_cast<float>(std::clamp(static_cast<int>(v), 0, std::max(0, static_cast<int>(r.options.size()) - 1)));
        r.value = v;
    }

    void send(int n, const std::vector<t_atom>& extra = {}) {
        if (n < 0 || n >= static_cast<int>(rows.size()) || rows[static_cast<size_t>(n)].kind == Divider) return;
        if (!extra.empty() && is(extra[0], "set")) {      // "<n> set <values>": changes them, sends nothing
            std::vector<t_atom> values(extra.begin() + 1, extra.end());
            Row& r = rows[static_cast<size_t>(n)];
            if (r.kind == List) r.args = values;
            else assign(r, static_cast<int>(values.size()), values.data());
            bad = -1;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (rows[static_cast<size_t>(n)].kind == List) {
            Row& field = rows[static_cast<size_t>(n)];
            if (!extra.empty()) field.args = extra;
            int needed = 0;
            takesArgs(field.msg, needed);
            if (static_cast<int>(field.args.size()) < needed) {      // nothing is sent: the field turns red
                bad = n;
                clock_delay(flash, 700);
                repaint(gramsci::LAYER_MAIN);
                return;
            }
        }
        eachBlock([this](int) {             // the mark moves to this row
            for (auto& each : rows) each.last = false;
            for (auto& p : pages)
                for (auto& each : p.rows) each.last = false;
        });
        rows[static_cast<size_t>(n)].last = true;
        current = lit = n;
        clock_delay(flash, 180);
        repaint(gramsci::LAYER_MAIN);

        const Row r = rows[static_cast<size_t>(n)];             // the patch may edit the list meanwhile

        // the arguments: the control's value (and label), or the ones given to "send"
        std::vector<t_atom> args = extra;
        if (r.kind == List) args = r.args;
        else if (r.kind == ColorPicker) {
            const std::string hex = gramsci::Color::fromHSB(r.cp_h, r.cp_s, r.cp_b).toHex();
            args.assign(1, t_atom{});
            SETSYMBOL(&args[0], gensym(hex.c_str()));
        } else if (r.kind != Message && r.kind != Bang) {
            args.assign(1, t_atom{});
            SETFLOAT(&args[0], r.value);
            if (r.kind == RSlider) {
                args.push_back(t_atom{});
                SETFLOAT(&args[1], r.value2);
            }
            if ((r.kind == Radio || r.kind == Menu) && !r.options.empty()) {
                args.push_back(t_atom{});
                SETSYMBOL(&args[1], gensym(r.options[static_cast<size_t>(r.value)].c_str()));
            }
        }
        bool used = false;
        std::vector<t_atom> msg = expand(r.msg, args, used);
        if (!used && !args.empty()) {
            if (r.kind == Radio || r.kind == Menu) msg.push_back(args[0]);
            else msg.insert(msg.end(), args.begin(), args.end());
        }

        if (gridded()) {                          // the block and the row
            t_atom a[2];
            SETFLOAT(&a[0], static_cast<t_float>(at));
            SETFLOAT(&a[1], static_cast<t_float>(ordinal(n)));
            outletList(1, 2, a);
        } else outletFloat(1, static_cast<float>(ordinal(n)));
        if (r.kind == Bang && msg.empty()) return outletBang(0);
        for (size_t from = 0, i = 0; i <= msg.size(); ++i) {
            if (i < msg.size() && !is(msg[i], "|")) continue;
            deliver(msg.data() + from, static_cast<int>(i - from));
            from = i + 1;
        }
    }

    // one message: to the outlet, or to a receiver ("-> name ...")
    void deliver(t_atom* a, int count) {
        if (count <= 0) return;
        if (is(a[0], "->")) {
            if (count < 2 || a[1].a_type != A_SYMBOL) return;
            t_pd* to = a[1].a_w.w_symbol->s_thing;
            if (!to) {
                pd_error(&hdr.pd, "gr.ctl: %s: no such object", a[1].a_w.w_symbol->s_name);
                return;
            }
            a += 2;
            count -= 2;
            if (!count) pd_bang(to);
            else if (a->a_type == A_SYMBOL) pd_typedmess(to, a->a_w.w_symbol, count - 1, a + 1);
            else if (count == 1) pd_float(to, atom_getfloat(a));
            else pd_list(to, &s_list, count, a);
            return;
        }
        if (a->a_type == A_SYMBOL) outletAnything(0, a->a_w.w_symbol, count - 1, a + 1);
        else if (count == 1) outletFloat(0, atom_getfloat(a));
        else outletList(0, count, a);
    }

    // $1 ... $a from the arguments, #$n and #@name from the patch; `used` tells if the arguments were taken
    std::vector<t_atom> expand(const std::vector<t_atom>& msg, const std::vector<t_atom>& args, bool& used) {
        namespace dollar = gramsci::dollar;
        int cargc = 0;
        t_atom* cargv = nullptr;
        int dzero = 0;
        if (t_canvas* cnv = canvas()) {
            canvas_setcurrent(cnv);
            if (t_symbol* z = canvas_realizedollar(cnv, gensym("$0"))) dzero = std::atoi(z->s_name);
            canvas_getargs(&cargc, &cargv);
            canvas_unsetcurrent(cnv);
        }
        auto number = [](float v) {
            t_atom a;
            SETFLOAT(&a, v);
            return a;
        };
        // $n: as in a message box, a missing argument is an error
        auto incoming = [&](int n) {
            if (n == 0) return number(0);
            used = true;
            if (n <= static_cast<int>(args.size())) return args[static_cast<size_t>(n - 1)];
            pd_error(&hdr.pd, "gr.ctl: $%d: argument number out of range", n);
            return number(0);
        };
        auto creation = [&](int n) {
            if (n == 0) return number(static_cast<float>(dzero));
            return n <= cargc ? cargv[n - 1] : number(0);
        };

        std::vector<t_atom> out, named;
        for (const t_atom& a : msg) {
            if (dollar::isAll(a)) {
                out.insert(out.end(), args.begin(), args.end());
                used = true;
                continue;
            }
            const char* s = a.a_type == A_SYMBOL ? a.a_w.w_symbol->s_name : "";
            if (!std::strchr(s, '$') && !std::strstr(s, "#@")) {
                out.push_back(a);
                continue;
            }
            const std::string token = s;
            std::string built;
            bool whole = false;
            for (size_t i = 0; i < token.size();) {
                const bool hash = token[i] == '#' && i + 1 < token.size();
                if (hash && token[i + 1] == '@' && i + 2 < token.size() && dollar::isIdentChar(token[i + 2])) {
                    size_t k = i + 2;
                    while (k < token.size() && dollar::isIdentChar(token[k])) ++k;
                    const bool found = dollar::findNamedArg(cargc, cargv, token.substr(i + 2, k - i - 2).c_str(), named);
                    if (i == 0 && k == token.size()) {          // alone: every value of the flag
                        if (found) out.insert(out.end(), named.begin(), named.end());
                        else out.push_back(number(0));
                        whole = true;
                    } else built += found ? word(named[0]) : "0";
                    i = k;
                    continue;
                }
                size_t d = i + (hash && token[i + 1] == '$' ? 1 : 0);
                if (token[d] != '$' || d + 1 >= token.size() || !std::isdigit(static_cast<unsigned char>(token[d + 1]))) {
                    built += token[i++];
                    continue;
                }
                const bool from_patch = d != i;
                int n = 0;
                for (++d; d < token.size() && std::isdigit(static_cast<unsigned char>(token[d])); ++d)
                    n = n * 10 + (token[d] - '0');
                const t_atom v = from_patch ? creation(n) : incoming(n);
                if (i == 0 && d == token.size()) {              // the token is the argument: keep its type
                    out.push_back(v);
                    whole = true;
                } else built += word(v);
                i = d;
            }
            if (!whole) {
                t_atom v;
                SETSYMBOL(&v, gensym(built.c_str()));
                out.push_back(v);
            }
        }
        return out;
    }

    // ------------------------------------------------------------------ layout
    float descriptionWidth() const {
        if (viewNow() == OneColumn) return 0.0f;
        if (split_desc >= 0.0f) return split_desc;
        float w = 0.0f;
        everyRow([&](const Row& r) {
            if (r.kind != Divider) w = std::max(w, textWidth(r.text, kSize));
        });
        return std::min(w, (gridded() ? w0 : full_w) * 0.45f);
    }
    // in the one column view a message row is named beside its trigger
    static std::string triggerLabel(const Row& r) { return r.text.empty() ? messageText(r) : r.text; }
    float optionWidth(const std::string& s) const { return kLead + textWidth(s, kSize) + 8.0f; }
    float naturalControl() const {
        float w = 0.0f;
        everyRow([&](const Row& r) {
            float need = 0.0f;
            if (r.kind == Divider) need = 0.0f;
            else if (r.kind == Message) need = viewNow() == OneColumn ? 20.0f + textWidth(triggerLabel(r), kSize) : 24.0f;
            else if (r.kind == Toggle || r.kind == Bang) need = 30.0f;
            else if (r.kind == Slider) need = 130.0f;
            else if (r.kind == Knob) need = 80.0f;
            else if (r.kind == RSlider) need = 160.0f;
            else if (r.kind == Number) need = kNumber;
            else if (r.kind == List) need = 130.0f;
            else if (r.kind == ColorPicker) need = 150.0f;
            else if (r.kind == Radio)
                for (const auto& o : r.options) need += optionWidth(o);
            else if (r.kind == Menu)
                for (const auto& o : r.options) need = std::max(need, textWidth(o, kSize) + 24.0f);
            w = std::max(w, need);
        });
        return w;
    }
    // what cannot be squeezed
    float leastControl() const {
        float w = 0.0f;
        everyRow([&](const Row& r) {
            float need = 0.0f;
            if (r.kind == Message) need = 24.0f;
            else if (r.kind == Toggle || r.kind == Bang) need = 30.0f;
            else if (r.kind == Slider) need = 70.0f;
            else if (r.kind == Knob) need = 60.0f;
            else if (r.kind == RSlider) need = 100.0f;
            else if (r.kind == Number) need = kNumber;
            else if (r.kind == List) need = 60.0f;
            else if (r.kind == ColorPicker) need = 110.0f;
            else if (r.kind == Menu) need = 40.0f;
            else if (r.kind == Radio)
                for (const auto& o : r.options) need += optionWidth(o);
            w = std::max(w, need);
        });
        return w;
    }
    float controlWidth() const { return split_ctl >= 0.0f ? std::max(split_ctl, leastControl()) : naturalControl(); }
    // the third column
    float messageX() const {
        const float cw = controlWidth();
        return controlX() + (cw > 0.0f ? cw + 12.0f : 0.0f);
    }
    float sliderWidth(const Row& r) const { return controlWidth() - (r.kind == RSlider ? 60.0f : 36.0f); }
    float controlX() const {
        const float d = descriptionWidth();
        return gripW() + (d > 0.0f ? 16.0f + d : 8.0f);
    }

    // ------------------------------------------------------------------ the menu
    float menuWidth() const {
        if (picking) return kCell * kIconCols + 8.0f;
        float w = 60.0f;
        for (const auto& o : rows[static_cast<size_t>(menu_row)].options) w = std::max(w, textWidth(o, kSize) + 20.0f);
        return std::ceil(w);
    }
    float menuHeight() const {
        if (picking) return kCell * static_cast<float>((iconNames().size() + kIconCols - 1) / kIconCols) + 8.0f;
        return kItem * static_cast<float>(rows[static_cast<size_t>(menu_row)].options.size()) + 6.0f;
    }
    float menuTop() const { return rowTop(menu_row) + heightOf(menu_row); }

    void openPicker(int i) {
        closeMenu();
        picking = true;
        openMenu(i);
    }
    void openMenu(int i) {
        menu_row = i;
        ui_tile = at;
        const float h = menuHeight();
        if (overlaySupported()) {
            setOverlay(true, static_cast<int>(x0 + controlX()) + captionLeft(), static_cast<int>(y0 + menuTop()) + captionTop(),
                       static_cast<int>(menuWidth()), static_cast<int>(h) + 1);
            raiseSelf();
        } else if (y0 + menuTop() + h > box_h || x0 + controlX() + menuWidth() > static_cast<float>(width())) {
            grown = true;
            sizeTo(std::max(static_cast<float>(width()), x0 + controlX() + menuWidth()), std::max(box_h, y0 + menuTop() + h));
        }
        repaint(gramsci::LAYER_ALL);
    }
    void closeMenu() {
        if (menu_row < 0) return;
        menu_row = -1;
        if (overlaySupported()) setOverlay(false, 0, 0, 1, 1);
        else if (grown) sizeTo(contentWidth(), box_h);
        grown = false;
        picking = false;
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ number boxes (as gr.numbox)
    void loadNumber(int i, int part = 0) {
        const Row& r = rows[static_cast<size_t>(i)];
        num = gramsci::NumEdit{};
        num.min_val = r.min;
        num.max_val = r.max;
        num.value = (r.kind == RSlider && part == 1) ? r.value2 : r.value;
        num_row = i;
        num_part = part;
    }

    std::string numberText(const Row& r) const {
        gramsci::NumEdit e;
        e.value = r.value;
        return e.display();
    }

    int powerAt(float x) const {
        std::string t = num.display();
        if (t.find('.') == std::string::npos) t += ".";
        float cur = controlX() + 4.0f;
        int idx = 0;
        for (; idx < static_cast<int>(t.size()); ++idx) {
            const float a = textWidth(t.substr(static_cast<size_t>(idx), 1), kSize);
            if (x < cur + a) break;
            cur += a;
        }
        const float zero = textWidth("0", kSize);
        while (idx >= static_cast<int>(t.size()) && x >= cur + zero && idx < static_cast<int>(t.size()) + 8) {
            cur += zero;
            ++idx;
        }
        return num.powerOfIndex(t, idx);
    }

    void sendNumber() {
        With w(*this, ui_tile);
        if (num_row < 0 || num_row >= static_cast<int>(rows.size())) return;
        Row& r = rows[static_cast<size_t>(num_row)];
        if (r.kind == RSlider) {
            if (num_part == 1) setRange(r, r.value, std::max(r.value, num.value));
            else setRange(r, std::min(num.value, r.value2), r.value2);
        } else {
            setValue(r, num.value);
        }
        send(num_row);
    }

    void startNumber(int i, int part = 0) {
        if (typing && typing != this) {
            GrCtl* other = typing;
            gramsci::StateLock lk(other->stateMutex());
            other->endEdit(true);
            other->endNumber(true);
        }
        if (num_row != i || num_part != part) loadNumber(i, part);
        ui_tile = at;
        typing = this;
        num_typing = true;
        num.locked = false;
        num.beginTyping();
        startKeys(false);
        repaint(gramsci::LAYER_ALL);
    }

    void endNumber(bool keep) {
        if (!num_typing) return;
        With w(*this, ui_tile);
        num_typing = false;
        if (typing == this) typing = nullptr;
        stopKeys();
        if (keep && num_row >= 0 && num_row < static_cast<int>(rows.size()) && num.commit()) {
            beginEdit();
            sendNumber();
        }
        repaint(gramsci::LAYER_ALL);
    }

    void startKeys(bool text) {
        stopKeys();
        // only PlugData needs the capture: Pd Vanilla has #key and #keyname
        if (needsKeyCapture() && gr_keymon::start(text)) {
            keymon_on = true;
            clock_delay(key_clock, 15.0);
        }
    }
    void stopKeys() {
        if (!keymon_on) return;
        keymon_on = false;
        gr_keymon::stop();
        clock_unset(key_clock);
    }

    void held(bool& shift, bool& alt, bool& command) const {
        shift = shift_key;
        alt = alt_key;
        command = command_key;
#ifdef __APPLE__
        const CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
        shift = shift || (flags & kCGEventFlagMaskShift);
        alt = alt || (flags & kCGEventFlagMaskAlternate);
        command = command || (flags & (kCGEventFlagMaskCommand | kCGEventFlagMaskControl));
#endif
    }

    void numberKey(int code) {
        With w(*this, ui_tile);
        using namespace gr_keymon;
        bool shift, alt, command;
        held(shift, alt, command);
        if (code == 10 || code == 13) return endNumber(true);
        if (code == 27) return endNumber(false);
        if (code == Click) return endNumber(true);
        if (code == SelectAll) { num.replace_on_type = true; num.caret = 0; }
        else if (code == Copy) gr_keymon::clipboardSet(num.buffer);
        else if (code == Cut) { gr_keymon::clipboardSet(num.buffer); num.buffer.clear(); num.caret = 0; num.replace_on_type = false; }
        else if (code == Paste) {
            for (char c : gr_keymon::clipboardGet())
                if (std::strchr("0123456789.-eE", c)) num.typeChar(c);
        }
        else if (code == 8 || code == 127) num.backspace();
        else if (code == Left) num.moveCaret("Left", command);
        else if (code == Right) num.moveCaret("Right", command);
        else if (code == Home) num.moveCaret("Home", command);
        else if (code == End) num.moveCaret("End", command);
        else if (code == Up || code == Down) {
            num.step(code == Up ? 1 : -1, shift, alt);
            beginEdit();
            sendNumber();                                   // at once
        } else if (code > 0 && code < 128 && std::strchr("0123456789.-eE", code)) num.typeChar(static_cast<char>(code));
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ mouse
    // the block under a point
    int blockAt(float x, float y) {
        int found = -1;
        eachBlock([&](int t) {
            if (x >= x0 && x < x0 + w0 && y >= y0 && y < y0 + h0) found = t;
        });
        return gridded() ? found : 0;
    }
    // with the lock open: the lines between blocks (x, y in the object)
    bool pressGridLine(float x, float y) {
        if (!gridded()) return false;
        int c = -1, r = -1;
        eachBlock([&](int) {
            if (col > 0 && std::abs(x - x0) <= 3.0f && y >= y0 && y < y0 + h0) c = col;
            if (std::abs(y - (y0 + h0)) <= 3.0f && x >= x0 && x < x0 + w0) r = row + sh - 1;
        });
        if (c >= 0) {
            split = SplitCol;
            split_index = c;
            split_from = x;
            float sum = 0.0f;
            for (float v : weights) sum += v;
            for (float& v : weights) v *= static_cast<float>(width()) / sum;      // as pixels
            split_a = weights[static_cast<size_t>(c - 1)];
            split_b = weights[static_cast<size_t>(c)];
        } else if (r >= 0) {
            split = SplitRow;
            split_index = r;
            split_from = y;
            split_a = extra[static_cast<size_t>(r)];
        } else return false;
        beginEdit();
        return true;
    }
    // and the two lines between the columns of a block (local x); a double click restores the automatic width
    bool pressColumnLine(float x, float y, bool again) {
        if (y < topH() || rows.empty()) return false;
        const bool desc = viewNow() != OneColumn && descriptionWidth() > 0.0f && std::abs(x - (controlX() - 7.0f)) <= 3.0f;
        const bool ctl = viewNow() == Full && std::abs(x - (messageX() - 6.0f)) <= 3.0f;
        if (!desc && !ctl) return false;
        beginEdit();
        if (again && split_index == (desc ? 1 : 2)) {
            (desc ? split_desc : split_ctl) = -1.0f;
            split_index = 0;
            fit();
            return true;
        }
        split = desc ? SplitDesc : SplitCtl;
        split_index = desc ? 1 : 2;
        return true;
    }
    void dragSplit(float x, float y) {
        if (split == SplitCol) {
            const float least = 80.0f, both = split_a + split_b;
            const float a = std::clamp(split_a + x - split_from, least, std::max(least, both - least));
            weights[static_cast<size_t>(split_index - 1)] = a;
            weights[static_cast<size_t>(split_index)] = std::max(1.0f, both - a);
            if (auto_width) full_w = static_cast<float>(width());
            auto_width = false;
        } else if (split == SplitRow) {
            extra[static_cast<size_t>(split_index)] = std::clamp(split_a + y - split_from, 0.0f, 600.0f);
        } else {
            With w(*this, ui_tile);
            const float lx = x - x0;
            if (split == SplitDesc) split_desc = std::clamp(lx - gripW() - 9.0f, 16.0f, std::max(16.0f, w0 - 60.0f));
            else split_ctl = std::clamp(lx - controlX() - 6.0f, leastControl(), std::max(leastControl(), w0 - controlX() - 20.0f));
        }
        fit();
    }

    void pressTab(float x, int armed) {
        const int k = tabAt(x);
        if (unlocked) {
            const auto spans = tabSpans();
            const float end = spans.back().x + spans.back().w;
            if (x >= end && x < end + 18.0f) {                 // "+"
                beginEdit();
                addPage("");
                startEditTitle(EditTab);
                return;
            }
        }
        if (k < 0) return;
        if (!unlocked) return pickPage(k);
        const Span sp = tabSpans()[static_cast<size_t>(k)];
        if (k == page && tabCount() > 1 && x >= sp.x + sp.w - 13.0f) {      // "x"
            if (rowsOf(k).empty() || armed == k) {
                beginEdit();
                removePage(k);
            } else doomed = k;
            repaint(gramsci::LAYER_ALL);
            return;
        }
        tab_was_shown = k == page;
        pickPage(k);
        move_tab = k;
        tab_moved = false;
        press_x = x;
    }

    void mousePressed(float x, float y, int, int mods) {
        drag_row = -1;
        move_row = -1;
        split = NoSplit;
        // where the click reports the modifiers it is authoritative: forget a Shift whose release was lost
        bool mods_known = !isPlugDataBackend();
#ifdef __APPLE__
        mods_known = true;
#endif
        if (mods_known && !(mods & 1)) shift_key = false;
        endNumber(true);
        const int armed = doomed;
        doomed = -1;
        move_tab = drop_tab = -1;
        if (edit_row >= 0) {
            bool inside = false, pencil = false;
            float rel_x = 0.0f;
            const bool list = edit_what == EditList;
            {
                With w(*this, edit_what == EditHeading ? at : ui_tile);
                float ex, ey, ew, eh;
                editorRect(ex, ey, ew, eh);
                const float ox = edit_what == EditHeading ? 0.0f : x0, oy = edit_what == EditHeading ? 0.0f : y0;
                inside = x >= ox + ex && x < ox + ex + ew && y >= oy + ey && y < oy + ey + eh;
                pencil = list && x >= ox + ex + ew && x < ox + ex + ew + 21.0f && y >= oy + ey && y < oy + ey + eh;
                rel_x = x - (ox + ex + 6.0f);
            }
            if (inside) {
                With w(*this, edit_what == EditHeading ? at : ui_tile);
                caret = editIndexFromX(rel_x);
                if (!(mods & 1)) sel_anchor = caret;
                edit_dragging = true;
                repaint(gramsci::LAYER_ALL);
                return;
            }
            endEdit(true);
            if (list) {
                if (pencil) return;                // the struck pencil closes it; any other click also acts
            } else {
                if (!unlocked) return;
            }
        }
        if (menu_row >= 0) return pressMenu(x, y);
        if (header && y < kHeaderH) {              // the buttons at the right of the header: lock and view
            const float right = static_cast<float>(width());
            if (x >= right - 24.0f) {
                beginEdit();
                setView(nextView());
            } else if (x >= right - 42.0f) setLocked(unlocked);
            return;
        }
        if (headingH() > 0.0f && y < gridTop()) {
            if (unlocked) startEditTitle(EditHeading);
            return;
        }
        if (unlocked && pressGridLine(x, y)) return;
        const int t = blockAt(x, y);
        if (t < 0) return;
        const bool again = clock_gettimesince(press_time) < 400.0;
        const bool same_tile = t == press_tile;
        press_tile = ui_tile = t;
        With w(*this, t);
        pressBlock(x - x0, y - y0, mods, armed, again && same_tile);
    }

    void pressMenu(float x, float y) {
        With w(*this, ui_tile);
        if (overlaySupported()) {                  // clicks on the popup arrive with the caption still counted
            x -= static_cast<float>(captionLeft());
            y -= static_cast<float>(captionTop());
        }
        x -= x0;
        y -= y0;
        const int row_of = menu_row;
        const bool icons = picking;
        const float px = controlX(), top = menuTop();
        const bool inside = x >= px && x <= px + menuWidth() && y >= top && y < top + menuHeight();
        const int k = static_cast<int>((y - top - 3.0f) / kItem);
        const int column = static_cast<int>((x - px - 4.0f) / kCell);
        const int cell = static_cast<int>((y - top - 4.0f) / kCell) * kIconCols + column;
        closeMenu();
        if (icons) {
            if (inside && column >= 0 && column < kIconCols && cell >= 0 && cell < static_cast<int>(iconNames().size())) {
                beginEdit();
                setRowIcon(rows[static_cast<size_t>(row_of)], iconNames()[static_cast<size_t>(cell)]);
                fit();
            }
            return;
        }
        if (inside && k >= 0 && k < static_cast<int>(rows[static_cast<size_t>(row_of)].options.size())) {
            beginEdit();
            setValue(rows[static_cast<size_t>(row_of)], static_cast<float>(k));
            send(row_of);
        }
    }

    // inside a block, x and y local to it
    void pressBlock(float x, float y, int mods, int armed, bool again) {
        if (titleH() > 0.0f && y < titleH()) {
            press_time = 0.0;
            if (unlocked) startEditTitle(EditTitle);
            return;
        }
        if (tabsH() > 0.0f && y < topH()) return pressTab(x, armed);
        const bool twice = again;
        press_time = clock_getlogicaltime();
        if (unlocked && x >= kGrip && x < w0 - kTools && pressColumnLine(x, y, twice)) return;
        const int i = rowAt(std::max(y, topH() + kPad));
        if (i >= static_cast<int>(rows.size())) {      // under the last row of this tab
            if (unlocked && rows.empty()) insertRow(0);
            return;
        }
        Row& r = rows[static_cast<size_t>(i)];
        const float cx = controlX(), cw = controlWidth();
        const bool doubled = twice && i == press_row;
        press_row = i;
        const bool on_message = viewNow() == Full && x >= messageX() - 4.0f;
        const bool on_control = r.kind != Message && r.kind != Divider && x >= cx - 4.0f && !on_message;
        if (unlocked) {
            const float right = w0;
            if (x >= right - 17.0f) return removeRow(i);
            if (x >= right - kTools) return insertRow(i + 1);
            if (hasTrigger(r) && x >= cx - 2.0f && x <= cx + 18.0f) return openPicker(i);
            move_row = i;
            row_moved = false;
            press_y = y;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (r.kind == Divider) return;
        if (!on_control) {
            // a message row sends from anywhere, a control row from its message
            if (r.kind == Message || r.kind == List || on_message) send(i);
            return;
        }
        if (r.kind == Menu) return openMenu(i);
        if (r.kind == List) {
            if (x >= cx + cw - 19.0f && x <= cx + cw + 2.0f) startList(i);
            else send(i);
            return;
        }
        beginEdit();
        const float along = x - cx;
        if (r.kind == Toggle) setValue(r, r.value != 0.0f ? 0.0f : 1.0f);
        else if (r.kind == Slider) {
            const float sw = sliderWidth(r);
            if (along > sw + 2.0f) { startNumber(i); return; }
            setValue(r, sliderValue(r, along));
            drag_row = i;
        } else if (r.kind == Knob) {
            if (along > 22.0f) { startNumber(i); return; }
            drag_row = i;
            last_y = y;
            if (doubled) setValue(r, r.min);
        } else if (r.kind == RSlider) {
            const float sw = sliderWidth(r);
            if (along > sw + 2.0f) {
                const float v1w = textWidth(number(r.value) + " ", kSize);
                startNumber(i, along > sw + 5.0f + v1w ? 1 : 0);
                return;
            }
            const float v = sliderValue(r, along), span = std::abs(r.max - r.min) * 0.04f;
            grabbed = (v > r.value + span && v < r.value2 - span) ? 2
                      : std::abs(v - r.value) <= std::abs(v - r.value2) && v <= r.value2 ? 0 : 1;
            grab_at = v;
            grab_lo = r.value;
            grab_hi = r.value2;
            drag_row = i;
            if (grabbed == 2) return;
            setRange(r, grabbed == 0 ? v : r.value, grabbed == 1 ? v : r.value2);
        } else if (r.kind == Number) {
            if (cw <= 0.0f || along > kNumber) return;
            drag_row = i;
            loadNumber(i);
            num_moved = false;
            last_y = y;
            if (mods & 1) num.lock(powerAt(x));
            if (doubled) {                          // a double click types at once
                press_row = -1;
                drag_row = -1;
                startNumber(i);
            }
            repaint(gramsci::LAYER_MAIN);
            return;                                 // a number is sent when it changes
        } else if (r.kind == ColorPicker) {
            const float rh = heightOf(i), py = rowTop(i);
            const float svW = std::max(36.0f, cw - 30.0f), svH = std::max(12.0f, rh - 8.0f);
            const float sx = cx, sy = py + 4.0f;
            if (x <= sx + svW + 3.0f) {
                r.cp_part = 1;
                r.cp_s = std::clamp((x - sx) / svW, 0.0f, 1.0f);
                r.cp_b = std::clamp(1.0f - (y - sy) / svH, 0.0f, 1.0f);
            } else {
                r.cp_part = 2;
                r.cp_h = std::clamp((y - sy) / svH, 0.0f, 1.0f);
            }
            drag_row = i;
            send(i);
            repaint(gramsci::LAYER_MAIN);
            return;
        } else if (r.kind == Radio) {
            float left = cx;
            for (size_t k = 0; k < r.options.size(); ++k) {
                left += optionWidth(r.options[k]);
                if (x < left || k + 1 == r.options.size()) {
                    setValue(r, static_cast<float>(k));
                    break;
                }
            }
        }
        send(i);
    }

    float sliderValue(const Row& r, float along) const {
        const float frac = std::clamp((along - 4.0f) / std::max(1.0f, sliderWidth(r) - 8.0f), 0.0f, 1.0f);
        const float v = r.min + (r.max - r.min) * frac;
        return std::abs(r.max - r.min) >= 20.0f ? std::round(v) : v;
    }

    void mouseDragged(float x, float y, float, float, int mods) {
        if (edit_dragging && edit_row >= 0) {
            With w(*this, edit_what == EditHeading ? at : ui_tile);
            float ex, ey, ew, eh;
            editorRect(ex, ey, ew, eh);
            const float ox = edit_what == EditHeading ? 0.0f : x0;
            caret = editIndexFromX(x - (ox + ex + 6.0f));
            repaint(gramsci::LAYER_ALL);
            return;
        }
        if (split != NoSplit) return dragSplit(x, y);
        With tile(*this, ui_tile);
        x -= x0;
        y -= y0;
        if (move_tab >= 0) {
            if (!tab_moved && std::abs(x - press_x) < 4.0f) return;
            tab_moved = true;
            const int to = tabAt(x);
            if (to >= 0 && to != move_tab) {
                beginEdit();
                movePage(move_tab, to);
                move_tab = to;
            }
            return;
        }
        if (move_row >= 0 && move_row < static_cast<int>(rows.size())) {
            if (!row_moved && std::abs(y - press_y) < 4.0f) return;
            row_moved = true;
            // over another tab: the release takes the row there
            const int over = tabsH() > 0.0f && y >= titleH() && y < topH() ? tabAt(x) : -1;
            if (over != drop_tab) repaint(gramsci::LAYER_MAIN);
            drop_tab = over != page ? over : -1;
            if (over >= 0) return;
            const int to = std::clamp(rowAt(y), 0, static_cast<int>(rows.size()) - 1);
            if (to != move_row) {
                moveRow(move_row, to);
                move_row = to;
            }
            return;
        }
        if (menu_row >= 0 || drag_row < 0 || drag_row >= static_cast<int>(rows.size())) return;
        Row& r = rows[static_cast<size_t>(drag_row)];
        const float before = r.value, before2 = r.value2;
        if (r.kind == Slider) setValue(r, sliderValue(r, x - controlX()));
        else if (r.kind == Knob) {
            const float dy = last_y - y;
            last_y = y;
            const float step = (r.max - r.min) / ((mods & 1) ? 400.0f : 120.0f);
            setValue(r, r.value + dy * step);
        } else if (r.kind == RSlider) {
            const float v = sliderValue(r, x - controlX());
            if (grabbed == 2) {
                const float d = std::clamp(v - grab_at, std::min(r.min, r.max) - grab_lo, std::max(r.min, r.max) - grab_hi);
                setRange(r, grab_lo + d, grab_hi + d);
            } else setRange(r, grabbed == 0 ? std::min(v, r.value2) : r.value, grabbed == 1 ? std::max(v, r.value) : r.value2);
        } else if (r.kind == ColorPicker) {
            const float rh = heightOf(drag_row), py = rowTop(drag_row);
            const float svW = std::max(36.0f, controlWidth() - 30.0f), svH = std::max(12.0f, rh - 8.0f);
            const float sx = controlX(), sy = py + 4.0f;
            if (r.cp_part == 1) {
                r.cp_s = std::clamp((x - sx) / svW, 0.0f, 1.0f);
                r.cp_b = std::clamp(1.0f - (y - sy) / svH, 0.0f, 1.0f);
            } else if (r.cp_part == 2) {
                r.cp_h = std::clamp((y - sy) / svH, 0.0f, 1.0f);
            }
            send(drag_row);
            repaint(gramsci::LAYER_MAIN);
            return;
        } else if (r.kind == Number && num_row == drag_row) {
            if (!num_moved && std::abs(last_y - y) <= 4.0f) return;
            num_moved = true;
            const float dy = last_y - y;
            if ((mods & 1) && !num.locked) num.lock(powerAt(x));
            if (num.locked) num.dragLocked(dy);
            else num.value = num.limit(num.value + dy);
            last_y = y;
            r.value = num.value;
        }
        if (r.value != before || r.value2 != before2) send(drag_row);
    }

    // a click without a drag on a number box starts typing
    void mouseReleased(float, float, int) {
        edit_dragging = false;
        if (split == SplitCol || split == SplitRow) {
            split = NoSplit;
            return;
        }
        split = NoSplit;
        With tile(*this, ui_tile);
        if (move_tab >= 0) {                        // a click on the tab already shown types its title
            move_tab = -1;
            if (!tab_moved && tab_was_shown) startEditTitle(EditTab);
            return;
        }
        if (move_row >= 0) {                        // a press without a drag types in the row
            const int i = move_row;
            move_row = -1;
            if (drop_tab >= 0) {
                const int to = drop_tab;
                drop_tab = -1;
                moveRowToPage(i, to);
            } else if (!row_moved && i < static_cast<int>(rows.size())) startEdit(i);
            else repaint(gramsci::LAYER_MAIN);
            return;
        }
        if (drag_row >= 0 && drag_row == num_row && !num_moved && !num_typing &&
            drag_row < static_cast<int>(rows.size()) && rows[static_cast<size_t>(drag_row)].kind == Number)
            startNumber(drag_row);
        drag_row = -1;
        num.locked = false;
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ drawing
    std::string clipped(std::string s, float room) const {
        if (textWidth(s, kSize) <= room) return s;
        while (!s.empty() && textWidth(s + "...", kSize) > room) {
            s.pop_back();
            while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();
        }
        return s + "...";
    }

    static std::string number(float v) {
        char b[32];
        std::snprintf(b, sizeof b, "%.5g", v);
        return b;
    }

    void text(gramsci::Graphics& g, const std::string& s, float x, float cy, float room, const gramsci::Color& c) const {
        g.setColor(c);
        drawTextCY(g, clipped(s, room), x, cy, room + 4.0f, kSize);
    }

    void drawNumberBox(gramsci::Graphics& g, const Row& r, int i, float x, float cy, float boxW) const {
        const bool active = at == ui_tile && i == num_row && (num_typing || drag_row == i);
        g.setColor(ink.well);
        g.fillRoundedRect(x, cy - 8.0f, boxW, 16.0f, 2.0f);
        g.setColor(num_typing && active ? ink.accent : ink.border);
        g.strokeRoundedRect(x, cy - 8.0f, boxW, 16.0f, 2.0f, 1.0f);
        const std::string t = num_typing && active ? num.buffer : active ? num.display() : numberText(r);
        int hl = -1;
        if (num_typing && active) hl = num.replace_on_type || num.caret >= static_cast<int>(t.size()) ? -1 : num.caret;
        else if (active && num.locked) hl = gramsci::NumEdit::indexOfPower(t, num.lock_power);
        float tx = x + 4.0f;
        size_t first = 0;                         // while typing, scroll so that the cursor stays visible
        if (num_typing && active)
            while (static_cast<int>(first) < num.caret &&
                   textWidth(t.substr(first, static_cast<size_t>(num.caret) - first + 1), kSize) > boxW - 10.0f) ++first;
        for (size_t c = first; c < t.size(); ++c) {
            const std::string one = t.substr(c, 1);
            const float w = textWidth(one, kSize);
            if (tx + w > x + boxW - 2.0f) break;
            const bool lit = static_cast<int>(c) == hl || (num_typing && active && num.replace_on_type);
            if (lit) {
                g.setColor(ink.accent);
                g.fillRect(tx, cy - 6.0f, w, 12.0f);
            }
            g.setColor(lit ? ink.accentInk : ink.text);
            drawTextCY(g, one, tx, cy, w + 3.0f, kSize);
            tx += w;
        }
        if (num_typing && active && !num.replace_on_type && num.caret >= static_cast<int>(t.size())) {    // appending
            g.setColor(ink.accent);
            g.fillRect(tx, cy - 6.0f, std::min(5.0f, x + boxW - tx - 2.0f), 12.0f);
        }
    }

    void drawControl(gramsci::Graphics& g, const Row& r, int i, float x, float cy, float w, bool sent) const {
        namespace ctl = gramsci::controls;
        const float range = r.max - r.min;
        auto frac = [&](float v) { return range != 0.0f ? (v - r.min) / range : 0.0f; };
        const bool typing_here = num_typing && at == ui_tile && i == num_row;
        if (r.kind == Toggle) ctl::check(g, x, cy - 8.0f, 16.0f, r.value != 0.0f, ink);
        else if (r.kind == Bang) ctl::bang(g, x, cy - 8.0f, 16.0f, sent, ink);
        else if (r.kind == Slider) {
            const float sw = sliderWidth(r);
            ctl::slider(g, x, cy - 8.0f, sw, 16.0f, frac(r.value), ink);
            if (typing_here) drawNumberBox(g, r, i, x + sw + 4.0f, cy, std::max(28.0f, w - sw - 4.0f));
            else text(g, number(r.value), x + sw + 5.0f, cy, w - sw - 4.0f, ink.text);
        } else if (r.kind == Knob) {
            const float kr = 8.5f, kx = x + kr + 2.0f;
            const float t = std::clamp(frac(r.value), 0.0f, 1.0f);
            const float a0 = 2.3561945f, sweep = 4.712389f;   // 135 deg .. 405 deg
            const float ang = a0 + t * sweep;
            g.setColor(ink.well);
            g.fillRoundedRect(kx - kr, cy - kr, kr * 2.0f, kr * 2.0f, kr);
            g.setColor(ink.border);
            g.strokeRoundedRect(kx - kr, cy - kr, kr * 2.0f, kr * 2.0f, kr, 1.0f);
            const int segs = std::max(2, static_cast<int>(t * 16.0f));
            if (t > 0.005f) {
                g.setColor(ink.accent);
                for (int s = 0; s < segs; ++s) {
                    const float p1 = a0 + (ang - a0) * (static_cast<float>(s) / segs);
                    const float p2 = a0 + (ang - a0) * (static_cast<float>(s + 1) / segs);
                    g.drawLine(kx + std::cos(p1) * (kr - 1.5f), cy + std::sin(p1) * (kr - 1.5f),
                               kx + std::cos(p2) * (kr - 1.5f), cy + std::sin(p2) * (kr - 1.5f), 2.0f);
                }
            }
            g.setColor(ink.text);
            g.drawLine(kx, cy, kx + std::cos(ang) * (kr - 2.0f), cy + std::sin(ang) * (kr - 2.0f), 1.5f);
            const float nx = x + kr * 2.0f + 7.0f;
            if (typing_here) drawNumberBox(g, r, i, nx, cy, std::max(28.0f, w - (nx - x)));
            else text(g, number(r.value), x + kr * 2.0f + 8.0f, cy, w - (kr * 2.0f + 8.0f), ink.text);
        } else if (r.kind == RSlider) {
            const float sw = sliderWidth(r);
            ctl::rslider(g, x, cy - 8.0f, sw, 16.0f, frac(r.value), frac(r.value2), ink);
            if (typing_here) drawNumberBox(g, r, i, x + sw + 4.0f, cy, std::max(28.0f, w - sw - 4.0f));
            else text(g, number(r.value) + " " + number(r.value2), x + sw + 5.0f, cy, w - sw - 4.0f, ink.text);
        } else if (r.kind == Number) drawNumberBox(g, r, i, x, cy, kNumber);
        else if (r.kind == Radio) {
            float left = x;
            for (size_t k = 0; k < r.options.size(); ++k) {
                ctl::radioDot(g, left + 6.0f, cy, 5.5f, static_cast<int>(k) == static_cast<int>(r.value), ink);
                text(g, r.options[k], left + kLead, cy, textWidth(r.options[k], kSize) + 2.0f, ink.text);
                left += optionWidth(r.options[k]);
            }
        } else if (r.kind == List) {
            const float bw = w - 20.0f;
            g.setColor(ink.well);
            g.fillRoundedRect(x, cy - 8.0f, bw, 16.0f, 2.0f);
            g.setColor(i == bad ? gramsci::Color(224, 80, 80) : ink.border);
            g.strokeRoundedRect(x, cy - 8.0f, bw, 16.0f, 2.0f, i == bad ? 1.4f : 1.0f);
            if (!r.args.empty()) text(g, joined(r.args), x + 4.0f, cy, bw - 8.0f, ink.text);
            else {
                int needed = 0;
                takesArgs(r.msg, needed);
                std::string hint;
                for (int k = 1; k <= needed; ++k) hint += (k > 1 ? " $" : "$") + std::to_string(k);
                text(g, needed ? hint : std::string("list..."), x + 4.0f, cy, bw - 8.0f, c_dim);
            }
            const bool open = edit_row == i && at == ui_tile && edit_what == EditList;     // the pencil: opens, closes
            g.setColor(open ? ink.accent : ink.thumb);
            g.drawLucideIcon(open ? "pencil-off" : "pencil", x + w - 14.0f, cy - 6.0f, 12.0f, 1.4f, false);
        } else if (r.kind == Menu && !r.options.empty()) {
            g.setColor(ink.well);
            g.fillRoundedRect(x, cy - 8.0f, w, 16.0f, 3.0f);
            text(g, r.options[static_cast<size_t>(r.value)], x + 5.0f, cy, w - 20.0f, ink.text);
            ctl::chevron(g, x + w - 9.0f, cy, ink);
        } else if (r.kind == ColorPicker) {
            const float rh = heightOf(i), sy = cy - rh * 0.5f + 4.0f, sh = std::max(12.0f, rh - 8.0f);
            const float svW = std::max(36.0f, w - 30.0f), hueX = x + svW + 6.0f, hueW = 12.0f;
            const int sx0 = static_cast<int>(std::round(x)), sy0 = static_cast<int>(std::round(sy));
            const int wi = std::max(2, static_cast<int>(std::round(svW)));
            const int hi = std::max(2, static_cast<int>(std::round(sh)));
            const float dx = 1.0f / static_cast<float>(wi - 1), dy = 1.0f / static_cast<float>(hi - 1);
            if (g.isRaster()) {
                std::vector<uint8_t> pxbuf(static_cast<size_t>(wi) * static_cast<size_t>(hi) * 4u);
                uint8_t* d = pxbuf.data();
                for (int gy = 0; gy < hi; ++gy) {
                    for (int gx = 0; gx < wi; ++gx, d += 4) {
                        const gramsci::Color c = gramsci::Color::fromHSB(r.cp_h, gx * dx, 1.0f - gy * dy);
                        d[0] = c.r; d[1] = c.g; d[2] = c.b; d[3] = 255;
                    }
                }
                g.blitRGBA(pxbuf.data(), wi, hi, static_cast<float>(sx0), static_cast<float>(sy0));
            } else {
                for (int gx = 0; gx < wi; ++gx) {
                    g.setColor(gramsci::Color::fromHSB(r.cp_h, gx * dx, 1.0f));
                    g.fillRect(static_cast<float>(sx0 + gx), static_cast<float>(sy0),
                               gx + 1 < wi ? 1.5f : 1.0f, static_cast<float>(hi));
                }
                for (int gy = 1; gy < hi; ++gy) {
                    g.setColor(gramsci::Color(0, 0, 0, static_cast<uint8_t>(gy * dy * 255.0f + 0.5f)));
                    g.fillRect(static_cast<float>(sx0), static_cast<float>(sy0 + gy), static_cast<float>(wi), 1.0f);
                }
            }
            g.setColor(ink.border);
            g.strokeRect(x, sy, svW, sh, 1.0f);
            const float px = x + r.cp_s * svW, py = sy + (1.0f - r.cp_b) * sh;
            g.setColor(r.cp_b > 0.55f ? gramsci::Color(20, 20, 20) : gramsci::Color(245, 245, 245));
            g.strokeEllipse(px - 3.5f, py - 3.5f, 7.0f, 7.0f, 1.5f);

            const int hx0 = static_cast<int>(std::round(hueX));
            for (int gy = 0; gy < hi; ++gy) {
                g.setColor(gramsci::Color::fromHSB(gy * dy, 1.0f, 1.0f));
                g.fillRect(static_cast<float>(hx0), static_cast<float>(sy0 + gy), hueW,
                           !g.isRaster() && gy + 1 < hi ? 1.5f : 1.0f);
            }
            g.setColor(ink.border);
            g.strokeRect(hueX, sy, hueW, sh, 1.0f);
            const float hy = sy + r.cp_h * sh;
            g.setColor(gramsci::Color(255, 255, 255));
            g.fillRect(hueX - 1.0f, hy - 1.0f, hueW + 2.0f, 2.0f);

            const gramsci::Color cur = gramsci::Color::fromHSB(r.cp_h, r.cp_s, r.cp_b);
            g.setColor(cur);
            g.fillRoundedRect(hueX + hueW + 4.0f, sy, 8.0f, sh, 2.0f);
        }
    }

    void drawIcon(gramsci::Graphics& g, const std::string& name, float x, float y, float size, const gramsci::Color& c) const {
        if (name == "bang") gramsci::controls::bang(g, x, y, size, false, ink);
        else {
            g.setColor(c);
            g.drawLucideIcon(name, x, y, size, 1.4f, false);
        }
    }

    void drawTrigger(gramsci::Graphics& g, const Row& r, float x, float cy, bool sent) const {
        const std::string name = iconOf(r);
        if (name == "bang") gramsci::controls::bang(g, x, cy - 8.0f, 16.0f, sent, ink);
        else drawIcon(g, name, x + 1.0f, cy - 7.0f, 14.0f, sent ? ink.accent : ink.text);
    }

    // over the row in edit mode: the grip, "insert below" and "remove"
    void drawTools(gramsci::Graphics& g, int i, float y, float h) const {
        const float w = w0, cy = y + h * 0.5f;
        g.setColor(at == ui_tile && i == move_row ? ink.accent : ink.thumb);
        for (int k = 0; k < 6; ++k)
            g.fillEllipse(2.2f + 3.2f * static_cast<float>(k % 2), cy - 5.0f + 4.0f * static_cast<float>(k / 2), 2.0f, 2.0f);
        g.setColor(c_bg);
        g.fillRect(w - kTools, y + 1.0f, kTools - 1.5f, h - 1.5f);
        g.setColor(ink.text);
        g.drawLucideIcon("plus", w - 31.0f, cy - 5.5f, 11.0f, 1.3f, false);
        g.drawLucideIcon("x", w - 15.0f, cy - 5.5f, 11.0f, 1.3f, false);
    }

    // three bars for the three columns: those of the current view are lit
    void drawViewButton(gramsci::Graphics& g, float x, float cy) const {
        for (int k = 0; k < 3; ++k) {
            const bool on = objectView() == Full || (objectView() == TwoColumns ? k < 2 : k == 1);
            g.setColor(on ? ink.accent : ink.border);
            g.fillRoundedRect(x + 4.5f * static_cast<float>(k), cy - 5.0f, 3.5f, 10.0f, 1.0f);
        }
    }

    void drawHeaderBar(gramsci::Graphics& g, float w) {
        const float cy = kHeaderH * 0.5f;
        g.setColor(c_header);
        g.fillRoundedRect(0.5f, 0.5f, w - 1.0f, kHeaderH, 5.0f);
        g.fillRect(0.5f, kHeaderH - 5.0f, w - 1.0f, 5.0f);
        g.setColor(ink.border);
        g.drawLine(1.0f, kHeaderH, w - 1.0f, kHeaderH, 1.0f);
        std::string t = title;
        while (t.size() > 1 && textWidth(t, 8.5f) > w - 52.0f) t.pop_back();
        drawObjectName(g, t, 8.0f, cy, 8.5f, ink.text, c_header);
        g.setColor(unlocked ? ink.accent : ink.thumb);
        g.drawLucideIcon(unlocked ? "lock-open" : "lock", w - 38.0f, cy - 5.5f, 11.0f, 1.3f, false);
        drawViewButton(g, w - 19.0f, cy);
    }

    void drawHeading(gramsci::Graphics& g, const std::string& s, float y, float w) const {
        const std::string t = clipped(s.empty() ? "title..." : s, w - 16.0f);
        g.setColor(s.empty() ? c_dim : ink.text);
        drawTextCY(g, t, 8.0f, y + kHeadingH * 0.5f, w - 12.0f, kHeadingSize);
    }

    void drawTabs(gramsci::Graphics& g, float w) const {
        const float top = titleH(), cy = top + kTabsH * 0.5f;
        const auto spans = tabSpans();
        for (int p = 0; p < tabCount(); ++p) {
            const Span sp = spans[static_cast<size_t>(p)];
            const bool on = p == page, over = at == ui_tile && p == drop_tab;
            if (on || over) {
                g.setColor(ink.accent.withAlpha(over ? 0.45f : 0.18f));
                g.fillRoundedRect(sp.x + 1.0f, top + 2.0f, sp.w - 2.0f, kTabsH - 3.0f, 3.0f);
                g.setColor(ink.accent.withAlpha(0.85f));
                g.strokeRoundedRect(sp.x + 1.5f, top + 2.5f, sp.w - 3.0f, kTabsH - 4.0f, 3.0f, 1.0f);
            }
            const bool closes = unlocked && on && tabCount() > 1;
            if (!on && std::any_of(rowsOf(p).begin(), rowsOf(p).end(), [](const Row& r) { return r.last; })) {
                g.setColor(ink.accent);                        // the last one sent is in that tab
                g.fillEllipse(sp.x + sp.w - 6.0f, top + 3.0f, 4.0f, 4.0f);
            }
            text(g, tabName(p), sp.x + 7.0f, cy, sp.w - 12.0f - (closes ? 11.0f : 0.0f), on ? ink.accent : c_dim);
            if (closes) {
                g.setColor(at == ui_tile && doomed == p ? gramsci::Color(224, 80, 80) : ink.text);
                g.drawLucideIcon("x", sp.x + sp.w - 13.0f, cy - 4.5f, 9.0f, 1.3f, false);
            }
        }
        if (unlocked) {
            g.setColor(ink.text);
            g.drawLucideIcon("plus", spans.back().x + spans.back().w + 4.0f, cy - 5.5f, 11.0f, 1.3f, false);
        }
        g.setColor(c_line);
        g.drawLine(1.0f, top + kTabsH, w - 1.0f, top + kTabsH, 1.0f);
    }

    void draw(gramsci::Graphics& g) {
        const float w = static_cast<float>(width()), h = box_h;
        g.setColor(c_bg);
        g.fillRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 5.0f);
        if (header) drawHeaderBar(g, w);
        if (headingH() > 0.0f) drawHeading(g, heading, headerH(), w);
        eachBlock([&](int) {
            const float ox = x0, oy = y0;
            g.translate(ox, oy);
            drawBlock(g);
            g.translate(-ox, -oy);
        });
        if (gridded())                             // the lines between blocks, draggable with the lock open
            eachBlock([&](int) {
                g.setColor(unlocked ? ink.accent.withAlpha(0.7f) : ink.border);
                const float t = unlocked ? 2.0f : 1.0f;
                if (col > 0) g.drawLine(x0, y0, x0, y0 + h0, t);
                if (row > 0 || gridTop() > 0.0f) g.drawLine(x0, y0, x0 + w0, y0, t);
                if (unlocked && row + sh == used_rows) g.drawLine(x0, y0 + h0 - 1.0f, x0 + w0, y0 + h0 - 1.0f, t);
            });
        g.setColor(ink.border);
        g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 5.0f, 1.0f);
        if (edit_row >= 0 && edit_what == EditHeading) drawEditor(g);
        if (menu_row >= 0 && !overlaySupported()) {
            With tile(*this, ui_tile);
            const float ox = x0, oy = y0;
            g.translate(ox, oy);
            drawMenu(g);
            g.translate(-ox, -oy);
        }
    }

    void drawDivider(gramsci::Graphics& g, const Row& r, float y, float h) const {
        const float cy = y + h * 0.5f, left = 6.0f + gripW(), right = w0 - 6.0f - toolsW();
        g.setColor(ink.border);
        if (r.text.empty()) {
            g.drawLine(left, cy, right, cy, 1.2f);
            return;
        }
        const float tw = std::min(textWidth(r.text, kSize), right - left - 20.0f);
        g.drawLine(left, cy + 1.0f, left + 6.0f, cy + 1.0f, 1.2f);
        g.drawLine(left + tw + 16.0f, cy + 1.0f, right, cy + 1.0f, 1.2f);
        text(g, r.text, left + 11.0f, cy + 1.0f, tw, ink.accent);
    }

    void drawBlock(gramsci::Graphics& g) {
        const float w = w0, h = h0;
        const bool editing = edit_row >= 0 && at == ui_tile && edit_what != EditHeading;
        if (titleH() > 0.0f) drawHeading(g, tile_title, 0.0f, w);
        if (tabsH() > 0.0f) drawTabs(g, w);

        const float textCol = descriptionWidth(), cw = controlWidth(), cx = controlX(), mx = messageX();
        float bottom = topH() + kPad;
        for (size_t i = 0; i < rows.size(); ++i) bottom += heightOf(static_cast<int>(i));
        float y = topH() + kPad;
        for (size_t i = 0; i < rows.size(); ++i) {
            const Row& r = rows[i];
            const float rh = heightOf(static_cast<int>(i)), cy = y + rh * 0.5f;
            const bool sent = static_cast<int>(i) == lit;
            if (r.kind == Divider) {
                drawDivider(g, r, y, rh);
                y += rh;
                continue;
            }
            if (i && rows[i - 1].kind != Divider) {
                g.setColor(c_line);
                g.drawLine(8.0f, y, w - 8.0f, y, 1.0f);
            }
            if (sent || (r.last && !unlocked)) {   // the flash of a bang, and the mark it leaves
                g.setColor(ink.accent.withAlpha(sent ? 0.38f : 0.11f));
                g.fillRect(1.5f, y + 0.5f, w - 3.0f, rh - 1.0f);
                g.setColor(ink.accent);
                g.fillRect(1.5f, y + 1.5f, 2.5f, rh - 3.0f);
            }
            g.setColor(c_line);                    // the columns: description, value, message
            if (textCol > 0.0f) g.drawLine(cx - 7.0f, y, cx - 7.0f, y + rh, 1.0f);
            if (viewNow() == Full) g.drawLine(mx - 6.0f, y, mx - 6.0f, y + rh, 1.0f);
            if (textCol > 0.0f && !r.text.empty()) text(g, r.text, 8.0f + gripW(), cy, textCol, ink.text);
            if (hasTrigger(r)) {
                drawTrigger(g, r, cx, cy, sent);
                if (r.kind == Message && viewNow() == OneColumn)
                    text(g, triggerLabel(r), cx + 20.0f, cy, cw - 20.0f, sent ? ink.accent : ink.text);
            } else drawControl(g, r, static_cast<int>(i), cx, cy, cw, sent);
            if (viewNow() == Full && w - mx - 8.0f - toolsW() >= 20.0f)
                text(g, messageText(r), mx, cy, w - mx - 8.0f - toolsW(), sent || r.kind == Message ? ink.text : (r.last ? ink.accent : c_dim));
            y += rh;
        }
        if (unlocked) {
            if (!rows.empty()) {                   // handles of the two column lines
                g.setColor(ink.accent.withAlpha(0.7f));
                if (textCol > 0.0f) g.fillRect(cx - 8.0f, bottom - 4.0f, 3.0f, 4.0f);
                if (viewNow() == Full) g.fillRect(mx - 7.0f, bottom - 4.0f, 3.0f, 4.0f);
            }
            for (size_t i = 0; i < rows.size(); ++i) drawTools(g, static_cast<int>(i), rowTop(static_cast<int>(i)), heightOf(static_cast<int>(i)));
            if (rows.empty()) text(g, "+ add a row", 8.0f, topH() + kPad + kRow * 0.5f, w - 16.0f, c_dim);
        }
        if (editing && (edit_what == EditTitle || edit_what == EditTab || edit_row < static_cast<int>(rows.size()))) drawEditor(g);
        (void)h;
    }

    // where the text is typed: in the block, or in the object for the general title
    void editorRect(float& x, float& y, float& w, float& h) const {
        x = 4.0f;
        w = w0 - 8.0f;
        if (edit_what == EditHeading) {
            w = static_cast<float>(width()) - 8.0f;
            y = headerH();
            h = kHeadingH;
        } else if (edit_what == EditTitle) {
            y = 0.0f;
            h = kHeadingH;
        } else if (edit_what == EditTab) {
            y = titleH();
            h = kTabsH;
        } else if (edit_what == EditList) {
            x = controlX() - 1.0f;
            w = controlWidth() - 18.0f;
            h = 18.0f;
            y = rowTop(edit_row) + (heightOf(edit_row) - h) * 0.5f;
        } else {
            y = rowTop(edit_row);
            h = heightOf(edit_row);
        }
    }
    void drawEditor(gramsci::Graphics& g) {
        float ex, y, ew, rh;
        editorRect(ex, y, ew, rh);
        const float cy = y + rh * 0.5f, room = ew - 12.0f, tx = ex + 6.0f;
        g.setColor(c_pop);
        g.fillRoundedRect(ex, y + 1.0f, ew, rh - 2.0f, 4.0f);
        g.setColor(ink.accent);
        g.strokeRoundedRect(ex, y + 1.0f, ew, rh - 2.0f, 4.0f, 1.2f);
        // a long line scrolls so that the cursor stays in sight
        size_t from = 0;
        while (from < caret && textWidth(buffer.substr(from, caret - from), kSize) > room - 4.0f) from = stepRight(from);
        const_cast<GrCtl*>(this)->edit_scroll_from = from;
        size_t to = buffer.size();
        while (to > caret && textWidth(buffer.substr(from, to - from), kSize) > room) to = stepLeft(to);
        const std::string shown = buffer.substr(from, to - from);
        if (hasSel()) {
            const size_t s0 = std::clamp(selStart(), from, to);
            const size_t s1 = std::clamp(selEnd(), from, to);
            if (s1 > s0) {
                const float sx = tx + textWidth(buffer.substr(from, s0 - from), kSize);
                const float sw = textWidth(buffer.substr(s0, s1 - s0), kSize);
                g.setColor(ink.accent.withAlpha(0.35f));
                g.fillRoundedRect(sx - 1.0f, y + 3.0f, sw + 2.0f, rh - 6.0f, 2.0f);
            }
        }
        g.setColor(ink.text);
        drawTextCY(g, shown, tx, cy, room + 8.0f, kSize);
        const float caret_x = tx + textWidth(buffer.substr(from, caret - from), kSize);
        g.setColor(ink.accent);
        g.drawLine(caret_x, y + 4.0f, caret_x, y + rh - 4.0f, 1.3f);
    }

    void drawOverlay(gramsci::Graphics& g) {
        if (menu_row < 0) return;
        With tile(*this, ui_tile);
        g.translate(-controlX(), -menuTop());
        drawMenu(g);
    }

    void drawMenu(gramsci::Graphics& g) {
        const Row& r = rows[static_cast<size_t>(menu_row)];
        const float x = controlX(), y = menuTop(), w = menuWidth(), h = menuHeight();
        g.setColor(c_pop);
        g.fillRoundedRect(x, y, w, h, 5.0f);
        g.setColor(ink.border);
        g.strokeRoundedRect(x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, 5.0f, 1.0f);
        if (picking) {
            const std::string chosen = iconOf(r);
            for (size_t k = 0; k < iconNames().size(); ++k) {
                const float ix = x + 4.0f + kCell * static_cast<float>(k % kIconCols);
                const float iy = y + 4.0f + kCell * static_cast<float>(k / kIconCols);
                const bool sel = chosen == iconNames()[k];
                if (sel) {
                    g.setColor(ink.accent);
                    g.fillRoundedRect(ix, iy, kCell, kCell, 3.0f);
                }
                drawIcon(g, iconNames()[k], ix + 2.0f, iy + 2.0f, 14.0f, sel ? ink.accentInk : ink.text);
            }
            return;
        }
        for (size_t k = 0; k < r.options.size(); ++k) {
            const float iy = y + 3.0f + kItem * static_cast<float>(k);
            const bool sel = static_cast<int>(k) == static_cast<int>(r.value);
            if (sel) {
                g.setColor(ink.accent);
                g.fillRoundedRect(x + 3.0f, iy, w - 6.0f, kItem, 3.0f);
            }
            text(g, r.options[k], x + 9.0f, iy + kItem * 0.5f, w - 12.0f, sel ? ink.accentInk : ink.text);
        }
    }

    // ------------------------------------------------------------------ messages
    // without "to", messages act on the first block
    void onFloat(int, float f) {
        With tile(*this, 0);
        send(indexOf(static_cast<int>(f)));
    }
    void onBang(int) {
        With tile(*this, 0);
        send(current);
    }
    // "<n> <a> <b> ...": row n with arguments
    void onList(int, int argc, t_atom* argv) {
        With tile(*this, 0);
        if (argc > 0) send(indexOf(static_cast<int>(atom_getfloat(argv))), std::vector<t_atom>(argv + 1, argv + argc));
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        const int first = argc > 0 ? static_cast<int>(atom_getfloat(argv)) : -1;
        if (sel == "to" && argc > 1) {                     // "to <block> <message>"
            if (first < 0 || first > 63) return;
            const bool fresh = first >= blockCount();
            ensureBlock(first);
            With tile(*this, first);
            if (argv[1].a_type == A_SYMBOL) blockMessage(argv[1].a_w.w_symbol->s_name, argc - 2, argv + 2, true);
            else if (argc == 2) send(indexOf(static_cast<int>(atom_getfloat(argv + 1))));
            else send(indexOf(static_cast<int>(atom_getfloat(argv + 1))), std::vector<t_atom>(argv + 2, argv + argc));
            if (fresh) fit();
        } else if (sel == "grid" && argc > 0) {
            beginEdit();
            setGrid(first, argc > 1 ? static_cast<int>(atom_getfloat(argv + 1)) : 1);
        } else if (sel == "gridcols" && argc > 0) {
            if (first != grid_cols) setGrid(first, grid_rows);
        } else if (sel == "gridrows" && argc > 0) {
            if (first != grid_rows) setGrid(grid_cols, first);
        } else if (sel == "span" && argc > 2 && first >= 0 && first < 64) {
            leaveAll();
            beginEdit();
            ensureBlock(first);
            {
                With tile(*this, first);
                sw = std::clamp(static_cast<int>(atom_getfloat(argv + 1)), 1, 8);
                sh = std::clamp(static_cast<int>(atom_getfloat(argv + 2)), 1, 8);
            }
            fillGrid();
            fit();
        } else if (sel == "removeblock" && argc > 0) {
            beginEdit();
            removeBlock(first);
        } else if (sel == "colweights") {
            weights.assign(static_cast<size_t>(grid_cols), 1.0f);
            for (int i = 0; i < argc && i < grid_cols; ++i) weights[static_cast<size_t>(i)] = std::max(1.0f, atom_getfloat(argv + i));
            fit();
        } else if (sel == "rowextra") {
            extra.assign(static_cast<size_t>(std::max(argc, used_rows)), 0.0f);
            for (int i = 0; i < argc; ++i) extra[static_cast<size_t>(i)] = std::max(0.0f, atom_getfloat(argv + i));
            fit();
        } else if (sel == "key" && argc > 0) {
            key(first);
        } else if (sel == "boxheight" && argc > 1) {       // written last in the saved state
            box_h = atom_getfloat(argv);
            auto_height = atom_getfloat(argv + 1) != 0.0f;
            last_top = above();
            if (auto_height) fit();
            else {
                layout(static_cast<float>(width()));
                sizeTo(static_cast<float>(width()), box_h);
                keepRowHeight();
            }
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "lock") {
            setLocked(argc == 0 || atom_getfloat(argv) != 0.0f);
        } else if (sel == "unlock") {
            setLocked(false);
        } else if ((sel == "icon" && argc > 0) || (sel == "iconindex" && argc > 0)) {
            const int k = sel == "icon" ? iconIndex(word(argv[0])) : static_cast<int>(atom_getfloat(argv));
            if (k >= 0 && k < static_cast<int>(iconNames().size())) icon = iconNames()[static_cast<size_t>(k)];
            else pd_error(this, "gr.ctl: unknown icon");
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "header") {
            setHeader(argc > 0 ? atom_getfloat(argv) != 0.0f : !header);
        } else if (sel == "title") {
            title = argc > 0 ? gramsci::atomsToText(argc, argv) : "gr.ctl";
            fit();
        } else if (sel == "heading") {
            heading = argc ? gramsci::atomsToText(argc, argv) : std::string();
            fit();
        } else if (sel == "fullwidth" && argc > 0) {
            const float v = std::max(40.0f, atom_getfloat(argv));
            if (std::abs(v - full_w) < 0.5f) return;
            full_w = v;
            auto_width = false;
            fit();
        } else if (sel == "viewindex" && argc > 0) {
            const int v = Full - std::clamp(static_cast<int>(atom_getfloat(argv)), 0, 2);
            if (v != objectView()) setView(v);
        } else if (sel == "view") {                        // full, two, one (or 3 2 1); alone: the next one
            const std::string name = argc > 0 ? word(argv[0]) : std::string();
            setView(argc > 0 ? viewCode(name, name == "next" ? nextView() : objectView()) : nextView());
        } else {
            With tile(*this, 0);
            blockMessage(sel, argc, argv, false);
        }
    }

    // the messages that act on the rows and tabs of the active block; command numbers skip the dividers
    void blockMessage(const std::string& sel, int argc, t_atom* argv, bool addressed) {
        const int first = argc > 0 ? static_cast<int>(atom_getfloat(argv)) : -1;
        const int i = indexOf(first);
        const bool known = argc > 0 && i >= 0;
        auto change = [&] {
            endEdit(false);
            endNumber(false);
            num_row = -1;
            beginEdit();
            closeMenu();
        };
        if (sel == "edit") {
            if (known) startEdit(i);
            else newRow();
        } else if (sel == "add") {
            change();
            rows.push_back(makeRow(argc, argv));
            fit();
        } else if (sel == "set" && argc > 1 && known) {
            change();
            rows[static_cast<size_t>(i)] = makeRow(argc - 1, argv + 1);
            fit();
        } else if (sel == "remove" && known) {
            change();
            rows.erase(rows.begin() + i);
            current = lit = -1;
            fit();
        } else if (sel == "clear") {
            change();
            rows.clear();
            current = lit = -1;
            fit();
        } else if ((sel == "value" || sel == "setvalue") && argc > 1 && known) {
            Row& r = rows[static_cast<size_t>(i)];
            assign(r, argc - 1, argv + 1);
            if (sel == "value") send(i);
            else repaint(gramsci::LAYER_MAIN);
        } else if (sel == "send" && known) {
            send(i, std::vector<t_atom>(argv + 1, argv + argc));
        } else if (sel == "index" && argc > 0) {
            send(i);
        } else if (sel == "move" && argc > 1) {
            const int to = indexOf(std::clamp(static_cast<int>(atom_getfloat(argv + 1)), 0, std::max(0, commandCount() - 1)));
            if (known && to >= 0) moveRow(i, to);
        } else if (sel == "tab" && argc > 0) {              // shown without output
            selectPage(first);
        } else if (sel == "tabs" && argc > 0) {              // one word a tab
            leaveRows();
            beginEdit();
            stash();
            pages.resize(static_cast<size_t>(argc));
            for (int p = 0; p < argc; ++p) pages[static_cast<size_t>(p)].title = word(argv[p]);
            unstash(std::min(page, argc - 1));
            fit();
        } else if (sel == "addtab") {
            beginEdit();
            addPage(argc ? gramsci::atomsToText(argc, argv) : std::string());
        } else if (sel == "removetab" && argc > 0) {
            beginEdit();
            removePage(first);
        } else if (sel == "tabname" && argc > 0 && first >= 0 && first < tabCount()) {
            beginEdit();
            pages[static_cast<size_t>(first)].title = argc > 1 ? gramsci::atomsToText(argc - 1, argv + 1) : std::string();
            fit();
        } else if (sel == "setat" && argc > 2) {             // setvalue on any tab, as presets recall it
            const int p = first;
            if (p < 0 || p >= tabCount()) return;
            const int shown = page;
            stash();
            unstash(p);
            const int k = indexOf(static_cast<int>(atom_getfloat(argv + 1)));
            if (k >= 0) assign(rows[static_cast<size_t>(k)], argc - 2, argv + 2);
            stash();
            unstash(shown);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "splits" && argc > 1) {
            split_desc = atom_getfloat(argv);
            split_ctl = atom_getfloat(argv + 1);
            fit();
        } else if (sel == "heading" && addressed) {
            tile_title = argc ? gramsci::atomsToText(argc, argv) : std::string();
            fit();
        } else if (sel == "view" && addressed) {            // a view of its own; alone: that of the object
            tview = argc > 0 ? viewCode(word(argv[0]), 0) : 0;
            fit();
        }
    }

    void assign(Row& r, int argc, t_atom* argv) const {
        if (argc < 1 || r.kind == Divider) return;
        if (r.kind == List) r.args.assign(argv, argv + argc);
        else if (r.kind == ColorPicker) {
            if (argc >= 3 && argv[0].a_type == A_FLOAT && argv[1].a_type == A_FLOAT && argv[2].a_type == A_FLOAT) {
                r.cp_h = std::clamp(atom_getfloat(argv), 0.0f, 1.0f);
                r.cp_s = std::clamp(atom_getfloat(argv + 1), 0.0f, 1.0f);
                r.cp_b = std::clamp(atom_getfloat(argv + 2), 0.0f, 1.0f);
            } else {
                gramsci::Color c = gramsci::Color::fromParam(argc, argv, gramsci::Color::fromHSB(r.cp_h, r.cp_s, r.cp_b));
                rgbToHsb(c, r.cp_h, r.cp_s, r.cp_b);
            }
        }
        else if (r.kind == RSlider) setRange(r, atom_getfloat(argv), argc > 1 ? atom_getfloat(argv + 1) : r.value2);
        else setValue(r, atom_getfloat(argv));
    }

    // one state message, to the first block or through "to"
    void blockLine(StateWriter& w, const char* sel, const Atoms& a) const {
        if (!gridded()) return w.msg(sel, a);
        Atoms full;
        full.f(static_cast<float>(at)).s(sel);
        full.v.insert(full.v.end(), a.v.begin(), a.v.end());
        w.msg("to", full);
    }
    static bool hasValue(const Row& r) {
        return r.kind != Message && r.kind != Bang && r.kind != Divider && (r.kind != List || !r.args.empty());
    }
    static void valueAtoms(Atoms& a, const Row& r) {
        if (r.kind == List) a.v.insert(a.v.end(), r.args.begin(), r.args.end());
        else if (r.kind == ColorPicker) a.f(r.cp_h).f(r.cp_s).f(r.cp_b);
        else if (r.kind == RSlider) a.f(r.value).f(r.value2);
        else a.f(r.value);
    }

    void saveBlock(StateWriter& w) {
        const bool tabbed = tabCount() > 1 || !pages[0].title.empty();
        if (!tile_title.empty()) {
            Atoms t;
            t.words(tile_title);
            blockLine(w, "heading", t);
        }
        if (tview) {
            Atoms t;
            t.s(tview == Full ? "full" : tview == TwoColumns ? "two" : "one");
            blockLine(w, "view", t);
        }
        for (int p = 0; p < tabCount(); ++p) {
            if (tabbed) {
                Atoms t;
                if (p == 0) t.f(0.0f);
                t.words(pages[static_cast<size_t>(p)].title);
                blockLine(w, p == 0 ? "tabname" : "addtab", t);
            }
            const auto& list = rowsOf(p);
            int n = 0;
            for (const Row& r : list) {
                if (emptyRow(r)) continue;
                Atoms a;
                if (r.kind == Divider) {
                    a.s("--").words(r.text);
                    blockLine(w, "add", a);
                    continue;
                }
                a.words(r.text).s(":");
                if (!r.spec.empty()) {
                    a.v.insert(a.v.end(), r.spec.begin(), r.spec.end());
                    a.s(":");
                }
                a.v.insert(a.v.end(), r.msg.begin(), r.msg.end());
                blockLine(w, "add", a);
                if (hasValue(r)) {
                    Atoms v;
                    v.f(static_cast<float>(n));
                    valueAtoms(v, r);
                    blockLine(w, "setvalue", v);
                }
                ++n;
            }
        }
        if (tabbed) blockLine(w, "tab", {static_cast<float>(page)});
        if (split_desc >= 0.0f || split_ctl >= 0.0f) blockLine(w, "splits", {split_desc, split_ctl});
    }

    void saveState(StateWriter& w) {
        if (gridded()) {
            w.msg("grid", {static_cast<float>(grid_cols), static_cast<float>(grid_rows)});
            eachBlock([&](int t) {
                if (sw != 1 || sh != 1) w.msg("span", {static_cast<float>(t), static_cast<float>(sw), static_cast<float>(sh)});
            });
        }
        eachBlock([&](int) { saveBlock(w); });
        if (gridded()) {
            Atoms c, r;
            bool columns = false, rows_added = false;
            for (float v : weights) {
                c.f(v);
                columns = columns || v != weights.front();
            }
            for (float v : extra) {
                r.f(v);
                rows_added = rows_added || v != 0.0f;
            }
            if (columns) w.msg("colweights", c);
            if (rows_added) w.msg("rowextra", r);
        }
        if (view_set) {
            Atoms v;
            v.s(view == Full ? "full" : view == TwoColumns ? "two" : "one");
            w.msg("view", v);
        }
        w.msg("boxheight", {box_h, auto_height ? 1.0f : 0.0f});
    }
    // a preset recalls the values, not the rows
    void savePreset(StateWriter& w) {
        eachBlock([&](int) {
            for (int p = 0; p < tabCount(); ++p) {
                int n = 0;
                for (const Row& r : rowsOf(p)) {
                    if (r.kind == Divider) continue;
                    if (hasValue(r)) {
                        Atoms a;
                        if (tabCount() > 1) a.f(static_cast<float>(p));
                        a.f(static_cast<float>(n));
                        valueAtoms(a, r);
                        blockLine(w, tabCount() > 1 ? "setat" : "setvalue", a);
                    }
                    ++n;
                }
            }
        });
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addInt("Width of the full view", "fullwidth", static_cast<int>(full_w), 40, 4000);
        b.addCombo("View", "viewindex", Full - objectView(), {"full", "two columns", "one column"});
        b.addBool("Header", "header", header);
        b.addCombo("Trigger icon", "iconindex", std::max(0, iconIndex(icon)), iconNames());
        b.addText("Title", "title", title.c_str());
        b.addText("General title (under the header)", "heading", heading.c_str());
        b.addInt("Grid columns", "gridcols", grid_cols, 1, 8);
        b.addInt("Grid rows", "gridrows", grid_rows, 1, 8);
        b.section("Appearance");
        themeProperty(b);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || argc < 1) return;
        gramsci::StateLock lk(stateMutex());
        onAnything(0, gensym(method), argc, argv);
    }
};

extern "C" void setup_gr0x2ectl(void) {
    GrCtl::registerClass("gr.ctl");
}
