/**
 * @file ddmenu.cpp
 * @brief gr.ddmenu - dropdown menu (C++17, gramsci.hpp)
 *
 * Features:
 *  - Closed state shows the current item + a Lucide arrow; click opens a popup list
 *    (the object grows downward while open and shrinks back when it closes)
 *  - Press-drag-release selects like a native menu; click-click also works
 *  - Items: plain text, separators, disabled "(items)", checked items,
 *    Lucide icons ("lucide:play", "lucide:play:Label")
 *  - Scrollable list (@maxvisible), hover highlight, auto-close after inactivity
 *  - populate: fills the menu from a folder (types, depth, prefix, prefix_mode); relative folders
 *    start at the patch's directory
 *  - Every attribute has a message and a field in the properties panel
 *  - Outlets: 0 = index, 1 = item text, 2 = info messages
 */

#include "gramsci.hpp"

#include <filesystem>

class GrDdMenu : public gramsci::Object<GrDdMenu> {
public:
    static constexpr bool hasLoadbang() { return true; }
    struct Item {
        std::string raw;     // text exactly as given (this is what is output)
        std::string label;   // text shown (without parentheses / icon prefix)
        std::string icon;    // Lucide icon name ("" = none)
        bool separator = false;
        bool enabled = true;
        bool checked = false;
    };

    enum class HitKind { None, Header, Item, Up, Down, Popup };
    struct Hit { HitKind kind = HitKind::None; int idx = -1; };

    struct Row { int idx; float y; float h; };
    struct Layout {
        float px = 0, py = 0, pw = 0, ph = 0;
        bool arrows = false;
        float upY = 0, downY = 0, arrowH = 0;
        std::vector<Row> rows;
    };

    // --- state ---
    std::vector<Item> items;
    int sel = -1;
    int hover = -1;
    int scroll = 0;
    bool open = false;
    bool press_opened = false;

    // --- look ---
    float base_w = 140.0f, base_h = 22.0f, row_h = 22.0f, font_size = 12.0f;
    int max_visible = 14;
    bool show_border = true;
    bool show_sel = true;
    std::string arrow_style = "chevron"; // chevron | updown | triangle | none
    std::string check_icon = "check";
    std::string placeholder;
    float timeout_ms = 6000.0f;
    int expected_w = -1, expected_h = -1;   // last size set by sizeTo()
    bool font_auto = true, row_auto = true; // font and row height follow the object height unless set
    bool grow_mode = false; // true: popup enlarges the object (PlugData / @grow); false: overlay outside the rect
    bool dark = true;
    bool quiet = false;     // changes made in the properties panel send nothing

    gramsci::Color c_bg, c_bg_open, c_pop, c_text, c_dim, c_accent, c_border, c_hover;

    // --- populate / prefix ---
    std::string prefix;
    int prefix_mode = 0; // 0 concatenate, 1 prepend (list), 2 ignore
    bool autopopulate = false;
    std::string folder;     // last folder given to populate
    int depth = 0;
    std::vector<std::string> types;

    t_clock* timeout_clock = nullptr;
    t_clock* scroll_clock = nullptr;
    int scroll_dir = 0; // -1 / +1 while the pointer rests on a scroll arrow
    float scroll_ms = 90.0f;

    ~GrDdMenu() {
        if (timeout_clock) clock_free(timeout_clock);
        if (scroll_clock) clock_free(scroll_clock);
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        base_w = std::max(24.0f, p.getFloat("width w", 140.0f));
        base_h = std::max(14.0f, p.getFloat("height h", 22.0f));
        font_auto = p.getFloat("fontsize fs", 0.0f) <= 0.0f;
        row_auto = p.getFloat("rowheight rowh", 0.0f) <= 0.0f;
        if (!font_auto) font_size = std::max(8.0f, p.getFloat("fontsize fs", 12.0f));
        if (!row_auto) row_h = std::max(14.0f, p.getFloat("rowheight rowh", base_h));
        autoMetrics();
        max_visible = std::max(0, static_cast<int>(p.getFloat("maxvisible maxvis", 14.0f)));
        show_border = p.getBool("border", true);
        show_sel = p.getBool("showsel", true);
        arrow_style = p.getString("arrow", "chevron");
        check_icon = p.getString("setcheck checkicon", "check");
        timeout_ms = std::max(0.0f, p.getFloat("timeout", 6000.0f));
        scroll_ms = std::max(20.0f, p.getFloat("scrollms", 90.0f));
        grow_mode = p.getBool("grow", false) || !overlaySupported();
        setGuiFps(p.getFloat("guifps fps", 30.0f));

        placeholder = p.getText("placeholder", "");

        applyTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);
        c_bg     = colorArg(p, "bgcolor bg", c_bg);
        if (p.hasFlag("bgcolor bg")) c_bg_open = openShade(c_bg);
        c_pop    = colorArg(p, "popcolor", c_pop);
        c_text   = colorArg(p, "textcolor text", c_text);
        c_accent = colorArg(p, "accent color", c_accent);
        c_border = colorArg(p, "bordercolor border", c_border);
        c_hover  = hoverShade();

        prefix = p.getText("prefix", "");
        prefix_mode = std::clamp(static_cast<int>(p.getFloat("prefix_mode", 0.0f)), 0, 2);
        autopopulate = p.getBool("autopopulate", false);
        depth = std::max(0, static_cast<int>(p.getFloat("depth", 0.0f)));
        for (const auto& v : p.getValues("types")) types.push_back(normalizeExt(v.raw));

        // items: positional atoms + @items
        for (const auto& v : p.positional()) addItem(v.raw);
        for (const auto& v : p.getValues("items")) addItem(v.raw);

        folder = p.getText("populate", "");
        if (!folder.empty()) populate(folder);
        else if (autopopulate && !prefix.empty()) populate("");

        sel = firstSelectable();
        if (p.hasFlag("index value")) sel = clampIndex(static_cast<int>(p.getFloat("index value", 0.0f)));

        timeout_clock = clock_new(this, reinterpret_cast<t_method>(&GrDdMenu::onTimeout));
        scroll_clock = clock_new(this, reinterpret_cast<t_method>(&GrDdMenu::onScrollTick));
        createInlets(1);
        createOutlets(3);
        setResizable(true, 32, 16, false);
        sizeTo(base_w, base_h);
    }

    // Resize (edit-mode handle / PlugData): the layout follows the new size
    // Every size WE set is remembered: PlugData reports it back through onResized (grow mode makes
    // the object taller while the popup is open), and that must not be taken for a user resize.
    void sizeTo(float w, float h) {
        setSize(w, h);
        expected_w = width();
        expected_h = height();
    }

    void onResized(int w, int h) {
        if (w == expected_w && h == expected_h) return;   // our own size, echoed back
        const bool wasOpen = open;
        if (open) {
            open = false;
            press_opened = false;
            clock_unset(timeout_clock);
            scroll_dir = 0;
            clock_unset(scroll_clock);
            if (!grow_mode) setOverlay(false, 0, 0, 1, 1);
        }
        base_w = std::max(24.0f, static_cast<float>(w));
        if (!(wasOpen && grow_mode)) base_h = std::max(14.0f, static_cast<float>(h));
        autoMetrics();
        sizeTo(base_w, base_h);
        repaint(gramsci::LAYER_ALL);
    }

    void autoMetrics() {
        if (font_auto) font_size = std::clamp(base_h * 0.55f, 8.0f, 48.0f);
        if (row_auto) row_h = std::max(14.0f, base_h);
    }

    // ---------------------------------------------------------------- drawing
    void draw(gramsci::Graphics& g) {
        const float w = base_w, h = base_h;
        const float r = 4.0f;

        // header
        g.setColor(open ? c_bg_open : c_bg);
        g.fillRoundedRect(0, 0, w, h, r);
        if (show_border || open) {
            g.setColor(open ? c_accent : c_border);
            g.strokeRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, r, 1.0f);
        }

        const float pad = 8.0f;
        float arrowW = (arrow_style == "none") ? 0.0f : h * 0.6f;
        float textMax = w - pad * 2.0f - arrowW - (arrowW > 0 ? 2.0f : 0.0f);
        if (sel >= 0 && sel < static_cast<int>(items.size())) {
            drawItemContent(g, items[sel], pad, h * 0.5f, textMax, c_text);
        } else if (!placeholder.empty()) {
            drawText(g, placeholder, pad, h * 0.5f, textMax, c_dim);
        }
        drawArrow(g, w - pad - arrowW + 2.0f, h * 0.5f, arrowW);

        if (open && grow_mode) drawPopup(g, layout());
    }

    // Overlay mode: popup drawn on its own surface, origin at the popup's top-left corner
    void drawOverlay(gramsci::Graphics& g) {
        if (!open) return;
        Layout L = layout();
        g.translate(-L.px, -L.py);
        drawPopup(g, L);
    }

    void drawPopup(gramsci::Graphics& g, const Layout& L) {
        g.setColor(c_pop);
        g.fillRoundedRect(L.px, L.py, L.pw, L.ph, 6.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(L.px + 0.5f, L.py + 0.5f, L.pw - 1.0f, L.ph - 1.0f, 6.0f, 1.0f);

        const float isz = iconSize();
        const float gutter = hasChecks() ? isz + 8.0f : 0.0f;
        const int n = static_cast<int>(items.size());

        for (const Row& row : L.rows) {
            const Item& it = items[row.idx];
            const float cy = row.y + row.h * 0.5f;
            if (it.separator) {
                g.setColor(c_border);
                g.drawLine(L.px + 10.0f, cy, L.px + L.pw - 10.0f, cy, 1.0f);
                continue;
            }
            if (row.idx == hover && it.enabled) {
                g.setColor(c_hover);
                g.fillRoundedRect(L.px + 3.0f, row.y + 1.0f, L.pw - 6.0f, row.h - 2.0f, 4.0f);
            }
            if (it.checked) {
                g.setColor(it.enabled ? c_text : c_dim);
                g.drawLucideIcon(check_icon, L.px + 9.0f, cy - isz * 0.5f, isz, 1.8f);
            }
            gramsci::Color col = !it.enabled ? c_dim
                                : (show_sel && row.idx == sel) ? c_accent : c_text;
            drawItemContent(g, it, L.px + 10.0f + gutter, cy, L.pw - 20.0f - gutter, col);
        }

        if (L.arrows) {
            const float asz = L.arrowH * 0.7f;
            const bool canUp = scroll > 0;
            const bool canDown = scroll + static_cast<int>(L.rows.size()) < n;
            g.setColor(canUp ? c_text : c_dim.withAlpha(0.5f));
            g.drawLucideIcon("chevron-up", L.px + L.pw * 0.5f - asz * 0.5f, L.upY + (L.arrowH - asz) * 0.5f, asz, 1.8f);
            g.setColor(canDown ? c_text : c_dim.withAlpha(0.5f));
            g.drawLucideIcon("chevron-down", L.px + L.pw * 0.5f - asz * 0.5f, L.downY + (L.arrowH - asz) * 0.5f, asz, 1.8f);
        }
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int) {
        armTimeout();
        Hit h = hit(x, y);
        if (!open) {
            if (h.kind == HitKind::Header && !items.empty()) {
                setOpen(true);
                press_opened = true;
            }
            return;
        }
        switch (h.kind) {
        case HitKind::Header:
            setOpen(false);
            break;
        case HitKind::Item:
            if (items[h.idx].enabled) {
                selectIndex(h.idx, true);
            } else {
                t_atom a[2];
                SETFLOAT(&a[0], static_cast<t_float>(h.idx));
                SETSYMBOL(&a[1], gensym(items[h.idx].raw.c_str()));
                outletAnything(2, gensym("disabled"), 2, a);
            }
            setOpen(false);
            break;
        case HitKind::None: setOpen(false); break; // click outside (overlay mode)
        case HitKind::Up:   scrollBy(-pageStep()); break;
        case HitKind::Down: scrollBy(+pageStep()); break;
        default: break;
        }
    }

    void mouseDragged(float x, float y, float, float, int) {
        armTimeout();
        updateHover(x, y);
    }

    void mouseReleased(float x, float y, int) {
        if (!press_opened) return;
        press_opened = false;
        if (!open) return;
        Hit h = hit(x, y);
        if (h.kind == HitKind::Item && items[h.idx].enabled) {
            selectIndex(h.idx, true);
            setOpen(false);
        }
    }

    void mouseMoved(float x, float y, int) {
        if (!open) return;
        armTimeout();
        updateHover(x, y);
    }

    // --------------------------------------------------------------- messages
    void onBang(int) { emitSelection(); }

    void onFloat(int, float f) {
        int i = static_cast<int>(f);
        if (i >= 0 && i < static_cast<int>(items.size())) selectIndex(i, true);
    }

    void onSymbol(int, t_symbol* s) {
        int i = findByName(s->s_name);
        if (i >= 0) selectIndex(i, true);
    }

    void onList(int, int argc, t_atom* argv) {
        if (argc < 1) return;
        if (argv[0].a_type == A_FLOAT) onFloat(0, atom_getfloat(&argv[0]));
        else onSymbol(0, atom_getsymbol(&argv[0]));
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel_name = s ? s->s_name : "";

        if (sel_name == "set" && argc >= 1 && argv[0].a_type == A_FLOAT) {
            selectIndex(static_cast<int>(atom_getfloat(&argv[0])), false);
        } else if (sel_name == "setsymbol" && argc >= 1) {
            int i = findByName(gramsci::atomsToText(argc, argv));
            if (i >= 0) selectIndex(i, false);
        } else if (sel_name == "append" || sel_name == "add") {
            for (int i = 0; i < argc; ++i) addItem(atomText(argv[i]));
            itemsChanged();
        } else if (sel_name == "items") {
            items.clear();
            for (int i = 0; i < argc; ++i) addItem(atomText(argv[i]));
            sel = firstSelectable();
            scroll = 0;
            itemsChanged();
        } else if (sel_name == "clear") {
            items.clear();
            sel = -1;
            itemsChanged();
        } else if (sel_name == "insert" && argc >= 2 && argv[0].a_type == A_FLOAT) {
            int at = std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, static_cast<int>(items.size()));
            for (int i = 1; i < argc; ++i) {
                items.insert(items.begin() + at, makeItem(atomText(argv[i])));
                if (sel >= at) ++sel;
                ++at;
            }
            itemsChanged();
        } else if ((sel_name == "delete" || sel_name == "remove") && argc >= 1) {
            int i = static_cast<int>(atom_getfloat(&argv[0]));
            if (i >= 0 && i < static_cast<int>(items.size())) {
                items.erase(items.begin() + i);
                if (sel == i) sel = items.empty() ? -1 : std::min(i, static_cast<int>(items.size()) - 1);
                else if (sel > i) --sel;
                itemsChanged();
            }
        } else if (sel_name == "rename" && argc >= 2) {
            int i = static_cast<int>(atom_getfloat(&argv[0]));
            if (i >= 0 && i < static_cast<int>(items.size())) {
                bool chk = items[i].checked;
                items[i] = makeItem(gramsci::atomsToText(argc - 1, argv + 1));
                items[i].checked = chk;
                itemsChanged();
            }
        } else if (sel_name == "icon" && argc >= 2) {
            int i = static_cast<int>(atom_getfloat(&argv[0]));
            if (i >= 0 && i < static_cast<int>(items.size())) {
                std::string name = atomText(argv[1]);
                items[i].icon = (name == "none") ? "" : name;
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (sel_name == "enableitem" && argc >= 1) {
            int i = static_cast<int>(atom_getfloat(&argv[0]));
            bool on = (argc < 2) || atom_getfloat(&argv[1]) != 0.0f;
            if (i >= 0 && i < static_cast<int>(items.size()) && !items[i].separator) {
                items[i].enabled = on;
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (sel_name == "checkitem" && argc >= 1) {
            int i = static_cast<int>(atom_getfloat(&argv[0]));
            float v = (argc >= 2) ? atom_getfloat(&argv[1]) : 1.0f;
            if (i >= 0 && i < static_cast<int>(items.size())) {
                items[i].checked = (v < 0.0f) ? !items[i].checked : (v != 0.0f);
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (sel_name == "clearchecks") {
            for (auto& it : items) it.checked = false;
            repaint(gramsci::LAYER_MAIN);
        } else if (sel_name == "open") {
            if (!items.empty()) setOpen(true);
        } else if (sel_name == "close") {
            setOpen(false);
        } else if (sel_name == "scroll" && argc >= 1) {
            scroll = static_cast<int>(atom_getfloat(&argv[0]));
            clampScroll();
            applySize();
        } else if (sel_name == "count") {
            infoFloat("count", static_cast<float>(items.size()));
        } else if (sel_name == "getitem" && argc >= 1) {
            int i = static_cast<int>(atom_getfloat(&argv[0]));
            if (i >= 0 && i < static_cast<int>(items.size())) infoItem("item", i);
        } else if (sel_name == "dump") {
            for (int i = 0; i < static_cast<int>(items.size()); ++i) infoItem("item", i);
        } else if (sel_name == "populate") {
            if (argc >= 1) folder = gramsci::atomsToText(argc, argv);
            populate(argc >= 1 ? folder : "");
        } else if (sel_name == "size" && argc >= 2) {
            base_w = std::max(24.0f, atom_getfloat(&argv[0]));
            base_h = std::max(14.0f, atom_getfloat(&argv[1]));
            autoMetrics();
            applySize();
        } else if (setParam(sel_name, argc, argv)) {
            repaint(gramsci::LAYER_ALL);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& name, int argc, t_atom* argv) {
        using gramsci::Color;
        // fields that may be left empty
        if (name == "itemlist") {            // items separated by "|" (properties panel)
            const std::string text = gramsci::atomsToText(argc, argv);
            items.clear();
            size_t from = 0;
            while (from <= text.size()) {
                size_t to = text.find('|', from);
                if (to == std::string::npos) to = text.size();
                const std::string item = trim(text.substr(from, to - from));
                if (!item.empty()) addItem(item);
                from = to + 1;
            }
            sel = firstSelectable();
            scroll = 0;
            itemsChanged();
        } else if (name == "placeholder") placeholder = gramsci::atomsToText(argc, argv);
        else if (name == "prefix") {
            prefix = gramsci::atomsToText(argc, argv);
            if (autopopulate) populate("");
        } else if (name == "folder") {
            folder = gramsci::atomsToText(argc, argv);
            if (!folder.empty()) populate(folder);
        } else if (name == "types") {
            std::istringstream in(gramsci::atomsToText(argc, argv));
            std::string ext;
            types.clear();
            while (in >> ext) types.push_back(normalizeExt(ext));
        } else if (name == "setcheck" || name == "checkicon") {
            check_icon = gramsci::atomsToText(argc, argv);
            if (check_icon.empty()) check_icon = "check";
        } else {
            if (argc < 1) return false;
            const float v = atom_getfloat(&argv[0]);
            const bool on = (v != 0.0f);
            if (name == "prefix_mode") prefix_mode = std::clamp(static_cast<int>(v), 0, 2);
            else if (name == "autopopulate") autopopulate = on;
            else if (name == "depth") depth = std::max(0, static_cast<int>(v));
            else if (name == "fontsize") {          // 0 = follow the height
                font_auto = v <= 0.0f;
                if (!font_auto) font_size = std::max(8.0f, v);
                autoMetrics();
                applySize();
            } else if (name == "rowheight") {       // 0 = follow the height
                row_auto = v <= 0.0f;
                if (!row_auto) row_h = std::max(14.0f, v);
                autoMetrics();
                applySize();
            } else if (name == "maxvisible") {
                max_visible = std::max(0, static_cast<int>(v));
                clampScroll();
                applySize();
            } else if (name == "arrow") {
                static const char* const kArrow[] = {"chevron", "updown", "triangle", "none"};
                int current = 0;
                for (int i = 0; i < 4; ++i) if (arrow_style == kArrow[i]) current = i;
                arrow_style = kArrow[gramsci::choiceIndex(argc, argv, {"chevron", "updown", "triangle", "none"}, current)];
            } else if (name == "timeout") {
                timeout_ms = std::max(0.0f, v);
                if (timeout_ms == 0.0f) clock_unset(timeout_clock);
                else armTimeout();
            } else if (name == "scrollms") scroll_ms = std::max(20.0f, v);
            else if (name == "guifps" || name == "fps") { if (v > 0.0f) setGuiFps(v); }
            else if (name == "grow") {
                const bool next = on || !overlaySupported();
                if (next != grow_mode) {
                    setOpen(false);
                    grow_mode = next;
                }
            } else if (name == "showsel") show_sel = on;
            else if (name == "border" && argc == 1 && argv[0].a_type == A_FLOAT) show_border = on;
            else if (name == "bordercolor" || name == "border") c_border = Color::fromParam(argc, argv, c_border);
            else if (name == "dark") {
                clearThemeName();
                applyTheme(on);
            }
            else if (name == "bgcolor" || name == "bg") {
                c_bg = Color::fromParam(argc, argv, c_bg);
                c_bg_open = openShade(c_bg);
            } else if (name == "popcolor") c_pop = Color::fromParam(argc, argv, c_pop);
            else if (name == "textcolor" || name == "text") c_text = Color::fromParam(argc, argv, c_text);
            else if (name == "accent" || name == "color") {
                c_accent = Color::fromParam(argc, argv, c_accent);
                c_hover = hoverShade();
            } else return false;
        }
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        if (items.empty()) { w.msg("clear"); return; }
        Atoms all;
        for (const auto& it : items) all.s(it.raw);
        w.msg("items", all);
        for (size_t i = 0; i < items.size(); ++i) {
            const Item& it = items[i];
            const Item plain = makeItem(it.raw);
            const float n = static_cast<float>(i);
            if (it.icon != plain.icon) w.msg("icon", Atoms{n}.s(it.icon.empty() ? "none" : it.icon));
            if (it.enabled != plain.enabled) w.msg("enableitem", {n, it.enabled ? 1.0f : 0.0f});
            if (it.checked) w.msg("checkitem", {n, 1.0f});
        }
        w.msg("set", {static_cast<float>(sel)});
    }
    bool savesProperty(const std::string& m) const { return m != "itemlist"; }
    void presetOutput() { emitSelection(); }
    void savedSize(int& w, int& h) const {            // never the size of the open list
        w = static_cast<int>(std::round(base_w));
        h = static_cast<int>(std::round(base_h));
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addText("Items (a | b | c)", "itemlist", itemsText().c_str());
        b.addText("Placeholder", "placeholder", placeholder.c_str());
        b.addInt("Visible rows (0 all)", "maxvisible", max_visible, 0, 100000);
        b.addFloat("Auto close (ms, 0 off)", "timeout", timeout_ms, 0.0f, 10000000.0f);
        b.addFloat("Scroll repeat (ms)", "scrollms", scroll_ms, 20.0f, 10000.0f);
        b.addBool("Grow when open", "grow", grow_mode);

        b.section("Folder");
        b.addText("Folder", "folder", folder.c_str());
        b.addText("File types", "types", typesText().c_str());
        b.addInt("Subfolder depth", "depth", depth, 0, 100);
        b.addText("Prefix", "prefix", prefix.c_str());
        b.addCombo("Prefix mode", "prefix_mode", prefix_mode, {"concatenate", "list", "ignore"});
        b.addBool("Populate on prefix", "autopopulate", autopopulate);

        b.section("Appearance");
        themeProperty(b);
        const int arrow = arrow_style == "updown" ? 1 : arrow_style == "triangle" ? 2 : arrow_style == "none" ? 3 : 0;
        b.addCombo("Arrow", "arrow", arrow, {"chevron", "updown", "triangle", "none"});
        b.addFloat("Font size (0 auto)", "fontsize", font_size, 0.0f, 48.0f);
        b.addFloat("Row height (0 auto)", "rowheight", row_h, 0.0f, 500.0f);
        b.addText("Check icon", "setcheck", check_icon.c_str());
        b.addBool("Border", "border", show_border);
        b.addBool("Highlight selection", "showsel", show_sel);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("List background", "popcolor", c_pop.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
        b.addColor("Accent", "accent", c_accent.toHex().c_str());
        b.addColor("Border color", "bordercolor", c_border.toHex().c_str());
        b.addFloat("Redraw rate (fps)", "guifps", guiFps(), 1.0f, 120.0f);
    }

    void onPropertyChange(const char* kind, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string name = method;
        const std::string type = kind ? kind : "";
        // the Vanilla dialog sends a field again when it loses focus: unchanged fields do nothing
        // (items, folder and automatic sizes would otherwise be rebuilt or frozen)
        if (type == "text") {
            const std::string now = name == "itemlist" ? itemsText() : name == "placeholder" ? placeholder
                                  : name == "prefix" ? prefix : name == "folder" ? folder
                                  : name == "types" ? typesText() : check_icon;
            if (collapse(gramsci::atomsToText(argc, argv)) == collapse(PropertyBuilder::tclq(now))) return;
        } else if (argc >= 1 && (name == "fontsize" || name == "rowheight")) {
            const float now = name == "fontsize" ? font_size : row_h;
            if (std::fabs(atom_getfloat(&argv[0]) - now) < 1e-3f) return;
        }
        quiet = true;
        if (setParam(name, argc, argv)) repaint(gramsci::LAYER_ALL);
        quiet = false;
    }

private:
    // ------------------------------------------------------------ item model
    static std::string atomText(const t_atom& a) {
        if (a.a_type == A_SYMBOL) return a.a_w.w_symbol->s_name;
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%g", static_cast<double>(a.a_w.w_float));
        return buf;
    }

    static Item makeItem(const std::string& raw) {
        Item it;
        it.raw = raw;
        it.label = raw;
        if (raw == "<separator>" || raw == "---") {
            it.separator = true;
            it.enabled = false;
            return it;
        }
        if (raw.size() >= 2 && raw.front() == '(' && raw.back() == ')') {
            it.enabled = false;
            it.label = raw.substr(1, raw.size() - 2);
        }
        if (it.label.rfind("lucide:", 0) == 0) {
            std::string rest = it.label.substr(7);
            size_t c = rest.find(':');
            it.icon = rest.substr(0, c);
            it.label = (c == std::string::npos) ? "" : rest.substr(c + 1);
        }
        return it;
    }

    void addItem(const std::string& raw) { items.push_back(makeItem(raw)); }

    int firstSelectable() const {
        for (int i = 0; i < static_cast<int>(items.size()); ++i)
            if (!items[i].separator && items[i].enabled) return i;
        return -1;
    }

    std::string itemsText() const {
        std::string out;
        for (const auto& it : items) out += (out.empty() ? "" : " | ") + it.raw;
        return out;
    }

    std::string typesText() const {
        std::string out;
        for (const auto& t : types) out += (out.empty() ? "" : " ") + t;
        return out;
    }

    static std::string trim(const std::string& s) {
        const size_t a = s.find_first_not_of(' '), b = s.find_last_not_of(' ');
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }

    static std::string collapse(const std::string& s) {
        std::istringstream in(s);
        std::string w, out;
        while (in >> w) out += (out.empty() ? "" : " ") + w;
        return out;
    }

    void itemsChanged() {
        if (items.empty()) sel = -1;
        else if (sel >= static_cast<int>(items.size())) sel = static_cast<int>(items.size()) - 1;
        clampScroll();
        hover = -1;
        if (items.empty() && open) setOpen(false);
        else applySize();
    }

    int clampIndex(int i) const {
        if (items.empty()) return -1;
        return std::clamp(i, -1, static_cast<int>(items.size()) - 1);
    }

    int findByName(const std::string& name) const {
        for (int i = 0; i < static_cast<int>(items.size()); ++i)
            if (!items[i].separator && items[i].enabled && (items[i].raw == name || items[i].label == name)) return i;
        return -1;
    }

    // ------------------------------------------------------------- selection
    void selectIndex(int i, bool output) {
        if (i < -1 || i >= static_cast<int>(items.size())) return;
        if (i >= 0 && (items[i].separator || !items[i].enabled)) return;
        sel = i;
        repaint(gramsci::LAYER_MAIN);
        if (output) emitSelection();
    }

    void emitSelection() {
        if (sel < 0 || sel >= static_cast<int>(items.size())) return;
        const std::string& raw = items[sel].raw;
        if (prefix_mode == 1 && !prefix.empty()) {
            t_atom a[2];
            SETSYMBOL(&a[0], gensym(prefix.c_str()));
            SETSYMBOL(&a[1], gensym(raw.c_str()));
            outletList(1, 2, a);
        } else {
            std::string txt = (prefix_mode == 0) ? prefix + raw : raw;
            t_atom a[1];
            SETSYMBOL(&a[0], gensym(txt.c_str()));
            outletAnything(1, &s_symbol, 1, a);
        }
        outletFloat(0, static_cast<float>(sel));
    }

    void infoFloat(const char* sel_name, float v) {
        if (quiet) return;
        t_atom a[1];
        SETFLOAT(&a[0], v);
        outletAnything(2, gensym(sel_name), 1, a);
    }

    void infoItem(const char* sel_name, int i) {
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETSYMBOL(&a[1], gensym(items[i].raw.c_str()));
        outletAnything(2, gensym(sel_name), 2, a);
    }

    // ---------------------------------------------------------------- layout
    float sepHeight() const { return std::max(6.0f, row_h * 0.45f); }
    float iconSize() const { return font_size * 1.25f; }
    int pageStep() const { return std::max(1, max_visible / 2); }

    bool hasChecks() const {
        for (const auto& it : items) if (it.checked) return true;
        return false;
    }

    int visibleCount() const {
        int n = static_cast<int>(items.size());
        return (max_visible > 0 && n > max_visible) ? max_visible : n;
    }

    void clampScroll() {
        int maxScroll = std::max(0, static_cast<int>(items.size()) - visibleCount());
        scroll = std::clamp(scroll, 0, maxScroll);
    }

    Layout layout() const {
        Layout L;
        const int n = static_cast<int>(items.size());
        const int vis = visibleCount();
        const int first = std::clamp(scroll, 0, std::max(0, n - vis));
        const float pad = 4.0f;
        L.arrows = vis < n;
        L.arrowH = row_h * 0.75f;
        L.px = 0.0f;
        L.pw = base_w;
        L.py = base_h + 2.0f;
        float y = L.py + pad;
        if (L.arrows) { L.upY = y; y += L.arrowH; }
        for (int i = first; i < first + vis; ++i) {
            float rh = items[i].separator ? sepHeight() : row_h;
            L.rows.push_back({i, y, rh});
            y += rh;
        }
        if (L.arrows) { L.downY = y; y += L.arrowH; }
        L.ph = (y + pad) - L.py;
        return L;
    }

    void applySize() {
        if (!grow_mode) {
            sizeTo(base_w, base_h);
            if (open && !items.empty()) {
                Layout L = layout();
                setOverlay(true, static_cast<int>(L.px), static_cast<int>(L.py),
                           static_cast<int>(std::ceil(L.pw)), static_cast<int>(std::ceil(L.ph)) + 1);
            } else {
                setOverlay(false, 0, 0, 1, 1);
            }
            repaint(gramsci::LAYER_ALL);
            return;
        }
        float h = base_h;
        if (open && !items.empty()) {
            Layout L = layout();
            h = L.py + L.ph + 1.0f;
        }
        sizeTo(base_w, h);
        repaint(gramsci::LAYER_ALL);
    }

    Hit hit(float x, float y) const {
        Hit r;
        if (x < 0.0f || x >= base_w || y < 0.0f) return r;
        if (y < base_h) { r.kind = HitKind::Header; return r; }
        if (!open) return r;
        Layout L = layout();
        if (y < L.py || y >= L.py + L.ph) return r;
        r.kind = HitKind::Popup;
        if (L.arrows) {
            if (y >= L.upY && y < L.upY + L.arrowH) { r.kind = HitKind::Up; return r; }
            if (y >= L.downY && y < L.downY + L.arrowH) { r.kind = HitKind::Down; return r; }
        }
        for (const Row& row : L.rows) {
            if (y >= row.y && y < row.y + row.h) {
                if (!items[row.idx].separator) { r.kind = HitKind::Item; r.idx = row.idx; }
                return r;
            }
        }
        return r;
    }

    // Hovering a scroll arrow scrolls the list continuously (no wheel events reach externals in PlugData)
    void setScrollDir(int dir) {
        if (dir == scroll_dir) return;
        scroll_dir = dir;
        if (dir != 0) {
            scrollBy(dir);
            clock_delay(scroll_clock, scroll_ms * 3.0f); // short pause before repeating
        } else {
            clock_unset(scroll_clock);
        }
    }

    static void onScrollTick(GrDdMenu* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->open || self->scroll_dir == 0) { self->scroll_dir = 0; return; }
        int before = self->scroll;
        self->scrollBy(self->scroll_dir);
        if (self->scroll == before) { self->scroll_dir = 0; return; } // reached the end
        clock_delay(self->scroll_clock, self->scroll_ms);
    }

    void updateHover(float x, float y) {
        Hit h = hit(x, y);
        setScrollDir(h.kind == HitKind::Up ? -1 : h.kind == HitKind::Down ? 1 : 0);
        int nh = (h.kind == HitKind::Item && items[h.idx].enabled) ? h.idx : -1;
        if (nh != hover) {
            hover = nh;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void scrollBy(int delta) {
        int old = scroll;
        scroll += delta;
        clampScroll();
        if (scroll != old) {
            hover = -1;
            applySize();
        }
    }

    void setOpen(bool on) {
        if (open == on) return;
        open = on;
        hover = -1;
        if (on) {
            // bring the current selection into view
            int vis = visibleCount();
            if (sel >= 0 && vis < static_cast<int>(items.size())) {
                if (sel < scroll) scroll = sel;
                else if (sel >= scroll + vis) scroll = sel - vis + 1;
            }
            clampScroll();
            armTimeout();
        } else {
            press_opened = false;
            clock_unset(timeout_clock);
            scroll_dir = 0;
            clock_unset(scroll_clock);
        }
        applySize();
        infoFloat("popup", on ? 1.0f : 0.0f);
    }

    void armTimeout() {
        if (open && timeout_ms > 0.0f && timeout_clock) clock_delay(timeout_clock, timeout_ms);
    }

    static void onTimeout(GrDdMenu* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->open) self->setOpen(false);
    }

    // --------------------------------------------------------------- theming
    gramsci::Color openShade(const gramsci::Color& bg) const { return gramsci::Color::lerp(bg, c_text, 0.06f); }
    gramsci::Color hoverShade() const { return c_accent.withAlpha(dark ? 0.28f : 0.20f); }

    void applyTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        if (dark) {
            c_bg      = Color::fromHSB(0, 0, 0.17f);
            c_bg_open = Color::fromHSB(0, 0, 0.21f);
            c_pop     = Color::fromHSB(0, 0, 0.15f);
            c_text    = Color::fromHSB(0, 0, 0.88f);
            c_dim     = Color::fromHSB(0, 0, 0.45f);
            c_border  = Color::fromHSB(0, 0, 0.30f);
            c_accent  = Color::fromHSB(0.58f, 0.55f, 0.98f);
        } else {
            c_bg      = Color::fromHSB(0, 0, 0.93f);
            c_bg_open = Color::fromHSB(0, 0, 0.88f);
            c_pop     = Color::fromHSB(0, 0, 0.98f);
            c_text    = Color::fromHSB(0, 0, 0.12f);
            c_dim     = Color::fromHSB(0, 0, 0.58f);
            c_border  = Color::fromHSB(0, 0, 0.72f);
            c_accent  = Color::fromHSB(0.58f, 0.75f, 0.60f);
        }
        c_hover = hoverShade();
    }

public:
    void onTheme(const gramsci::theme::Theme& t) {
        dark      = t.dark();
        c_bg      = t.surface;
        c_bg_open = openShade(c_bg);
        c_pop     = t.well;
        c_text    = t.text;
        c_dim     = t.textDim;
        c_border  = t.border;
        c_accent  = t.accent;
        c_hover   = hoverShade();
    }
private:

    // ------------------------------------------------------------- rendering
    bool isPlugData() const { return hdr.gfx.plugdata_draw_callback != nullptr; }

    // Vanilla's built-in bitmap font is ASCII only: fold Latin-1 letters to their base letter
    static std::string foldLatin1(const std::string& s) {
        static const char* map = "AAAAAAACEEEEIIIIDNOOOOO*OUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (c < 0x80) out += static_cast<char>(c);
            else if ((c == 0xC3) && i + 1 < s.size()) {
                unsigned char d = static_cast<unsigned char>(s[i + 1]);
                out += (d >= 0x80 && d <= 0xBF) ? map[d - 0x80] : '?';
                ++i;
            } else if ((c & 0xC0) != 0x80) out += '?';
        }
        return out;
    }

    void drawText(gramsci::Graphics& g, const std::string& text, float x, float cy,
                  float maxw, const gramsci::Color& col) const {
        if (maxw <= 4.0f || text.empty()) return;
        std::string t = vectorText() ? text : foldLatin1(text);
        // cut by the measured width (proportional fonts), whole UTF-8 characters only
        if (textWidth(t, font_size) > maxw) {
            size_t cut = t.size();
            do {
                if (cut > 0) --cut;
                while (cut > 0 && (static_cast<unsigned char>(t[cut]) & 0xC0) == 0x80) --cut;
            } while (cut > 0 && textWidth(t.substr(0, cut) + "...", font_size) > maxw);
            t = t.substr(0, cut) + "...";
        }
        float ty = isPlugData() ? cy - font_size * 0.5f
                                : cy - 3.5f * std::max(1.0f, font_size / 8.0f);
        g.setColor(col);
        g.drawText(t, x, ty, maxw, font_size);
    }

    void drawItemContent(gramsci::Graphics& g, const Item& it, float x, float cy,
                         float maxw, const gramsci::Color& col) const {
        if (!it.icon.empty()) {
            const float isz = iconSize();
            g.setColor(col);
            g.drawLucideIcon(it.icon, x, cy - isz * 0.5f, isz, 1.6f);
            x += isz + 6.0f;
            maxw -= isz + 6.0f;
        }
        drawText(g, it.label, x, cy, maxw, col);
    }

    void drawArrow(gramsci::Graphics& g, float x, float cy, float size) const {
        if (arrow_style == "none" || size <= 0.0f) return;
        g.setColor(open ? c_accent : c_text);
        if (arrow_style == "triangle") {
            float tw = size * 0.55f;
            gramsci::Path p(x + (size - tw) * 0.5f, cy - tw * 0.3f);
            if (open) {
                p.moveTo(x + (size - tw) * 0.5f, cy + tw * 0.25f);
                p.lineTo(x + (size + tw) * 0.5f, cy + tw * 0.25f);
                p.lineTo(x + size * 0.5f, cy - tw * 0.3f);
            } else {
                p.moveTo(x + (size - tw) * 0.5f, cy - tw * 0.25f);
                p.lineTo(x + (size + tw) * 0.5f, cy - tw * 0.25f);
                p.lineTo(x + size * 0.5f, cy + tw * 0.3f);
            }
            p.close();
            g.fillPath(p);
        } else if (arrow_style == "updown") {
            g.drawLucideIcon("chevrons-up-down", x, cy - size * 0.5f, size, 1.8f);
        } else {
            g.drawLucideIcon(open ? "chevron-up" : "chevron-down", x, cy - size * 0.5f, size, 1.8f);
        }
    }

    // -------------------------------------------------------------- populate
    static std::string normalizeExt(std::string e) {
        if (!e.empty() && e[0] == '.') e.erase(0, 1);
        std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return std::tolower(c); });
        return e;
    }

    bool typeAllowed(const std::filesystem::path& f) const {
        if (types.empty()) return true;
        std::string e = normalizeExt(f.extension().string());
        return std::find(types.begin(), types.end(), e) != types.end();
    }

    void populate(const std::string& dirArg) {
        namespace fs = std::filesystem;
        std::string dir = dirArg.empty() ? prefix : dirArg;
        std::error_code ec;
        if (!dir.empty() && canvas()) {
            char full[MAXPDSTRING];
            canvas_makefilename(canvas(), dir.c_str(), full, MAXPDSTRING);   // relative to the patch
            if (fs::is_directory(full, ec)) dir = full;
        }
        fs::path root(dir);
        if (dir.empty() || !fs::is_directory(root, ec)) {
            infoFloat("populate", 0.0f);
            return;
        }
        std::vector<std::string> found;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            if (it.depth() >= depth) it.disable_recursion_pending();
            const fs::path& pth = it->path();
            std::string name = pth.filename().string();
            if (name.empty() || name[0] == '.') {
                if (it->is_directory(ec)) it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec) || !typeAllowed(pth)) continue;
            found.push_back(fs::relative(pth, root, ec).generic_string());
        }
        std::sort(found.begin(), found.end(), [](const std::string& a, const std::string& b) {
            return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](unsigned char x, unsigned char y) {
                return std::tolower(x) < std::tolower(y);
            });
        });
        items.clear();
        for (const auto& f : found) addItem(f);
        sel = firstSelectable();
        scroll = 0;
        itemsChanged();
        infoFloat("populate", static_cast<float>(items.size()));
    }
};

extern "C" void setup_gr0x2eddmenu(void) {
    GrDdMenu::registerClass("gr.ddmenu");
}
