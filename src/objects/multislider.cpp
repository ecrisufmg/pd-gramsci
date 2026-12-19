/**
 * @file multislider.cpp
 * @brief gr.multislider: a row (or column) of bars edited all at once, for Pure Data and PlugData
 *
 * Any number of bars (1..4096) in a value range, drawn as bars, line, points or steps, vertical or horizontal.
 *  - drag: paints the values, filling the bars the pointer jumped over
 *  - Shift + drag (or the "ramp" tool): straight line from the first point to the pointer
 *  - Alt + drag (or the "smooth" tool): smooths the bars the pointer passes over
 *  - double click: the bar goes back to the origin
 * It can also scroll as a history, follow a step cursor and copy to and from Pd arrays.
 * Bars are numbered from 0.
 */

#include "gramsci.hpp"
#include "gr_transport.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

namespace {

constexpr int kMaxBars = 4096;

enum class BarStyle { Bar, Line, Point, Step };
const char* const kStyles[] = {"bar", "line", "point", "step"};

enum class Tool { Draw, Ramp, Smooth };
const char* const kTools[] = {"draw", "ramp", "smooth"};

std::string formatValue(float v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.4g", static_cast<double>(v));
    return b;
}

}  // namespace

class GrMultislider : public gramsci::Object<GrMultislider> {
public:
    static constexpr bool hasLoadbang() { return true; }
    using Color = gramsci::Color;

    enum class Item { Draw, Ramp, Smooth, Undo, Redo, Random, Sort, Reset };
    struct Slot { Item id; const char* name; float x, w; };
    struct Lay {
        float px, py, pw, ph;           // plot
        float headerH, toolY, toolH;    // 0 = hidden
    };

    std::vector<float> values = std::vector<float>(16, 0.0f);
    std::vector<float> initial;
    float v_min = 0.0f, v_max = 1.0f;
    float step = 0.0f;                  // 0: continuous
    float origin_value = 0.0f;
    bool auto_origin = true;            // origin = zero, or the end of the range closest to it
    BarStyle style = BarStyle::Bar;
    Tool tool = Tool::Draw;
    bool horizontal = false;
    bool history = false;               // floats scroll in at the end
    bool fit_list = true;               // a list sets the number of bars
    bool show_header = true;
    bool expanded = true;
    int expanded_h = 0;
    bool show_toolbar = true;
    bool dark_theme = true;
    int gap = 1;
    int grid = 3;                       // lines across the value axis
    float fps = 30.0f;
    std::string label = "gr.multislider";

    int cursor = -1;                    // highlighted step
    int hover = -1;
    bool dragging = false;
    Tool drag_tool = Tool::Draw;
    int last_index = 0, anchor_index = 0;
    float last_value = 0.0f, anchor_value = 0.0f;
    std::vector<float> snapshot;        // values when a ramp started
    std::vector<float> drag_before;     // values when a mouse edit started
    std::vector<std::vector<float>> undo_stack;
    std::vector<std::vector<float>> redo_stack;
    static constexpr size_t kMaxUndo = 64;
    std::chrono::steady_clock::time_point last_click{};
    float last_click_x = -100.0f, last_click_y = -100.0f;
    std::mt19937 rng{std::random_device{}()};

    Color c_bg, c_header, c_border, c_grid, c_bar, c_hl, c_text, c_on;
    Color c_tool{0, 0, 0};
    Color c_tool_ink{150, 160, 180};

    // ------------------------------------------------------------------ colors
    static bool alike(const Color& a, const Color& b) {
        const int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
        return dr * dr + dg * dg + db * db < 60 * 60;
    }

    void applyPalette(bool dark) {
        c_tool = Color(0, 0, 0);
        c_tool_ink = Color(150, 160, 180);
        if (dark) {
            c_bg = Color(30, 34, 44);      c_header = Color(24, 27, 35);    c_border = Color(55, 62, 78);
            c_grid = Color(58, 66, 84);    c_bar = Color(111, 143, 224);    c_hl = Color(245, 195, 60);
            c_text = Color(150, 160, 180); c_on = Color(60, 195, 120);
        } else {
            c_bg = Color(240, 242, 246);   c_header = Color(228, 231, 238); c_border = Color(195, 200, 210);
            c_grid = Color(200, 206, 218); c_bar = Color(60, 95, 190);      c_hl = Color(215, 140, 20);
            c_text = Color(80, 90, 110);   c_on = Color(40, 165, 90);
        }
    }

    void onTheme(const gramsci::theme::Theme& t) {
        const gramsci::transport::Look look = gramsci::transport::lookFrom(t);
        dark_theme = t.dark();
        c_bg = t.well;
        c_header = t.surface;
        c_border = t.border;
        c_grid = t.grid;
        c_bar = t.graph;
        c_hl = alike(t.led, t.graph) ? t.text : t.led;
        c_text = t.text;
        c_on = look.play;
        c_tool = look.bar;
        c_tool_ink = look.icon;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        const bool bipolar = p.getBool("bipolar bi", false);
        v_min = p.getFloat("min", p.getPositionalFloat(1, bipolar ? -1.0f : 0.0f));
        v_max = p.getFloat("max", p.getPositionalFloat(2, 1.0f));
        const auto range = p.getFloatList("range");
        if (range.size() >= 2) { v_min = range[0]; v_max = range[1]; }
        step = std::max(0.0f, p.getFloat("step", 0.0f));
        auto_origin = !p.has("origin");
        if (!auto_origin) origin_value = p.getFloat("origin", 0.0f);

        const std::vector<float> given = p.getFloatList("values");
        int count = static_cast<int>(p.getFloat("bars n", p.getPositionalFloat(0, given.empty() ? 16.0f : static_cast<float>(given.size()))));
        count = std::clamp(count, 1, kMaxBars);
        values.assign(static_cast<size_t>(count), origin());
        for (size_t i = 0; i < given.size() && i < values.size(); ++i) values[i] = snap(given[i]);
        initial = values;

        style = static_cast<BarStyle>(indexOfName(p.getString("style", "bar"), kStyles, 4, 0));
        tool = static_cast<Tool>(indexOfName(p.getString("tool", "draw"), kTools, 3, 0));
        horizontal = p.getBool("horizontal", false);
        history = p.getBool("history", false);
        fit_list = p.getBool("fit", true);
        show_header = p.getBool("header", true);
        show_toolbar = p.getBool("toolbar", true);
        gap = std::clamp(static_cast<int>(p.getFloat("gap", 1.0f)), 0, 40);
        grid = std::clamp(static_cast<int>(p.getFloat("grid", 3.0f)), 0, 100);
        label = p.getText("label", label);
        fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);

        setSize(p.getFloat("width w", horizontal ? 180.0f : 320.0f), p.getFloat("height h", horizontal ? 240.0f : 150.0f));
        expanded = !p.getBool("collapsed", false);
        expanded_h = std::max(height(), 70);
        if (!expanded && show_header) setSize(width(), 17);
        setResizable(true, 24, 17, false);

        dark_theme = p.getBool("dark", true) && !p.getBool("light", false);
        applyPalette(dark_theme);
        useTheme(p);
        // explicit colors win over the theme
        c_bg = colorArg(p, "bgcolor bg", c_bg);
        c_bar = colorArg(p, "barcolor accent", c_bar);
        c_hl = colorArg(p, "hlcolor", c_hl);
        c_text = colorArg(p, "textcolor", c_text);
        c_grid = colorArg(p, "gridcolor", c_grid);

        createInlets(2);
        createOutlets(2);
    }

    static int indexOfName(const std::string& s, const char* const* names, int n, int fallback) {
        for (int i = 0; i < n; ++i)
            if (s == names[i]) return i;
        return fallback;
    }

    // ------------------------------------------------------------------ values
    int count() const { return static_cast<int>(values.size()); }
    float lo() const { return std::min(v_min, v_max); }
    float hi() const { return std::max(v_min, v_max); }

    float origin() const { return std::clamp(auto_origin ? 0.0f : origin_value, lo(), hi()); }

    // inside the range and on the step grid (counted from the minimum)
    float snap(float v) const {
        if (!std::isfinite(v)) v = origin();
        v = std::clamp(v, lo(), hi());
        if (step > 0.0f) v = std::clamp(v_min + std::round((v - v_min) / step) * step, lo(), hi());
        return v;
    }

    // position of a value along the axis, 0 at the minimum and 1 at the maximum
    float toNorm(float v) const {
        const float span = v_max - v_min;
        return span != 0.0f ? std::clamp((v - v_min) / span, 0.0f, 1.0f) : 0.0f;
    }

    float fromNorm(float n) const { return snap(v_min + std::clamp(n, 0.0f, 1.0f) * (v_max - v_min)); }

    void resnapAll() {
        for (auto& v : values) v = snap(v);
    }

    void setCount(int n) {
        n = std::clamp(n, 1, kMaxBars);
        values.resize(static_cast<size_t>(n), origin());
        if (cursor >= n) cursor = -1;
        hover = -1;
    }

    // ------------------------------------------------------------------ output
    void emitPair(int i, float v) {
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], v);
        outletList(1, 2, a);
    }

    void emitList() {
        std::vector<t_atom> a(values.size());
        for (size_t i = 0; i < values.size(); ++i) SETFLOAT(&a[i], values[i]);
        outletList(0, static_cast<int>(a.size()), a.data());
    }

    // redraws and reports an edit: the bars that changed (right outlet), then the whole list. Without changes
    // nothing is sent, unless `always`
    void commit(const std::vector<float>& before, bool output, bool always = false) {
        repaint(gramsci::LAYER_MAIN);
        if (!output) return;
        std::vector<std::pair<int, float>> changed;
        const bool resized = before.size() != values.size();
        if (!resized)
            for (size_t i = 0; i < values.size(); ++i)
                if (values[i] != before[i]) changed.push_back({static_cast<int>(i), values[i]});
        if (!resized && changed.empty() && !always) return;
        // sent from copies: what comes back through the outlets may edit the values again
        for (const auto& c : changed) emitPair(c.first, c.second);
        emitList();
    }

    void push(const std::vector<float>& in, bool output) {
        if (in.empty()) return;
        const size_t n = values.size();
        for (float v : in) values.push_back(snap(v));
        values.erase(values.begin(), values.begin() + static_cast<long>(values.size() - n));
        repaint(gramsci::LAYER_MAIN);
        if (output) emitList();
    }

    void setCursor(int i, bool output) {
        cursor = (i >= 0 && i < count()) ? i : -1;
        repaint(gramsci::LAYER_MAIN);
        if (output && cursor >= 0) emitPair(cursor, values[static_cast<size_t>(cursor)]);
    }

    // straight line between two bars (both included)
    void line(int i0, float a, int i1, float b) {
        const int from = std::min(i0, i1), to = std::max(i0, i1);
        for (int i = std::max(0, from); i <= std::min(count() - 1, to); ++i) {
            const float t = i1 == i0 ? 1.0f : static_cast<float>(i - i0) / static_cast<float>(i1 - i0);
            values[static_cast<size_t>(i)] = snap(a + t * (b - a));
        }
    }

    // each bar between `from` and `to` moves toward the mean of its neighbours
    void smooth(int from, int to, int passes) {
        from = std::max(0, from);
        to = std::min(count() - 1, to);
        for (int p = 0; p < passes; ++p) {
            const std::vector<float> src = values;
            for (int i = from; i <= to; ++i) {
                const float prev = src[static_cast<size_t>(std::max(0, i - 1))];
                const float next = src[static_cast<size_t>(std::min(count() - 1, i + 1))];
                values[static_cast<size_t>(i)] = snap(0.25f * prev + 0.5f * src[static_cast<size_t>(i)] + 0.25f * next);
            }
        }
    }

    void randomize(float a, float b) {
        std::uniform_real_distribution<float> dist(0.0f, 1.0f);
        for (auto& v : values) v = snap(a + dist(rng) * (b - a));
    }

    bool readArray(const std::string& name) {
        auto* ga = reinterpret_cast<t_garray*>(pd_findbyclass(gensym(name.c_str()), garray_class));
        int n = 0;
        t_word* vec = nullptr;
        if (!ga || !garray_getfloatwords(ga, &n, &vec) || n < 1) {
            pd_error(this, "gr.multislider: no array '%s'", name.c_str());
            return false;
        }
        if (fit_list) setCount(n);
        for (int i = 0; i < std::min(n, count()); ++i) values[static_cast<size_t>(i)] = snap(vec[i].w_float);
        return true;
    }

    void writeArray(const std::string& name) {
        auto* ga = reinterpret_cast<t_garray*>(pd_findbyclass(gensym(name.c_str()), garray_class));
        if (!ga) {
            pd_error(this, "gr.multislider: no array '%s'", name.c_str());
            return;
        }
        garray_resize_long(ga, count());
        int n = 0;
        t_word* vec = nullptr;
        if (!garray_getfloatwords(ga, &n, &vec)) return;
        for (int i = 0; i < std::min(n, count()); ++i) vec[i].w_float = values[static_cast<size_t>(i)];
        garray_redraw(ga);
    }

    // ------------------------------------------------------------------ geometry
    void setExpanded(bool exp) {
        if (!show_header) exp = true;
        if (expanded == exp) return;
        if (!exp) expanded_h = std::max(height(), 70);
        expanded = exp;
        setSize(width(), exp ? std::max(expanded_h, 70) : 17);
        repaint(gramsci::LAYER_ALL);
    }

    Lay lay() const {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        Lay L;
        L.headerH = (!expanded || (show_header && H >= 70.0f)) ? 17.0f : 0.0f;
        L.toolH = (expanded && show_toolbar && H >= 100.0f && W >= 110.0f) ? 20.0f : 0.0f;
        L.toolY = H - L.toolH - 1.0f;
        L.px = 4.0f;
        L.pw = std::max(4.0f, W - 8.0f);
        L.py = L.headerH > 0.0f ? L.headerH + 4.0f : 4.0f;
        const float bottom = L.toolH > 0.0f ? L.toolY - 3.0f : H - 4.0f;
        L.ph = std::max(4.0f, bottom - L.py);
        return L;
    }

    int indexAt(const Lay& L, float x, float y) const {
        const float t = horizontal ? (y - L.py) / L.ph : (x - L.px) / L.pw;
        return std::clamp(static_cast<int>(std::floor(t * static_cast<float>(count()))), 0, count() - 1);
    }

    // room kept at both ends of the value axis, so that points and lines at the limits are not cut
    float valuePad(const Lay& L) const {
        return style == BarStyle::Bar ? 0.0f : std::min(0.2f, 4.0f / (horizontal ? L.pw : L.ph));
    }

    float valueAt(const Lay& L, float x, float y) const {
        const float t = horizontal ? (x - L.px) / L.pw : 1.0f - (y - L.py) / L.ph;
        const float pad = valuePad(L);
        return fromNorm((t - pad) / (1.0f - 2.0f * pad));
    }

    // tool bar items: the three tools on the left, the actions on the right; what does not fit is left out
    std::vector<Slot> toolSlots() const {
        std::vector<Slot> v;
        const float W = static_cast<float>(width());
        const float fs = 8.0f;
        float x = 6.0f;
        const Item tools[] = {Item::Draw, Item::Ramp, Item::Smooth};
        for (int i = 0; i < 3; ++i) {
            const float w = textWidth(kTools[i], fs) + 10.0f;
            if (x + w > W - 4.0f) break;
            v.push_back({tools[i], kTools[i], x, w});
            x += w + 2.0f;
        }
        float r = W - 6.0f;
        const std::pair<Item, const char*> actions[] = {{Item::Reset, "reset"}, {Item::Sort, "sort"}, {Item::Random, "random"}};
        for (const auto& a : actions) {
            const float w = textWidth(a.second, fs) + 8.0f;
            if (r - w < x + 6.0f) break;
            r -= w;
            v.push_back({a.first, a.second, r, w});
        }
        r -= 4.0f;
        const std::pair<Item, const char*> hist_btns[] = {{Item::Redo, "redo"}, {Item::Undo, "undo"}};
        for (const auto& b : hist_btns) {
            const float w = 16.0f;
            if (r - w < x + 4.0f) break;
            r -= w;
            v.push_back({b.first, b.second, r, w});
            r -= 2.0f;
        }
        return v;
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        const Lay L = lay();
        const bool shift = (mods & 1) != 0;
        const bool alt = (mods & (isPlugDataBackend() ? 4 : 2)) != 0;
        const auto now = std::chrono::steady_clock::now();
        const bool dbl = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click).count() < 350 &&
                         std::abs(x - last_click_x) < 5.0f && std::abs(y - last_click_y) < 5.0f;
        last_click = dbl ? std::chrono::steady_clock::time_point{} : now;
        last_click_x = x;
        last_click_y = y;
        dragging = false;

        if (L.toolH > 0.0f && y >= L.toolY) {
            for (const auto& s : toolSlots())
                if (x >= s.x - 1.0f && x <= s.x + s.w + 1.0f) pressTool(s.id);
            return;
        }
        if (L.headerH > 0.0f && y <= L.headerH) {
            const float W = static_cast<float>(width());
            if (!expanded || x >= W - 20.0f) setExpanded(!expanded);
            return;
        }

        const std::vector<float> before = values;
        const int i = indexAt(L, x, y);
        hover = i;
        if (dbl) {
            values[static_cast<size_t>(i)] = snap(origin());
            if (values != before) pushUndo(before);
            commit(before, true);
            return;
        }
        dragging = true;
        drag_before = before;
        drag_tool = shift ? Tool::Ramp : (alt ? Tool::Smooth : tool);
        anchor_index = last_index = i;
        anchor_value = last_value = valueAt(L, x, y);
        snapshot = values;
        if (drag_tool == Tool::Smooth) smooth(i - 1, i + 1, 1);
        else values[static_cast<size_t>(i)] = anchor_value;
        commit(before, true);
        repaint(gramsci::LAYER_MAIN);   // the hover readout, even if nothing changed
    }

    void pushUndo(const std::vector<float>& prev) {
        if (prev == values) return;
        if (undo_stack.size() >= kMaxUndo) undo_stack.erase(undo_stack.begin());
        undo_stack.push_back(prev);
        redo_stack.clear();
    }

    void doUndo() {
        if (undo_stack.empty()) return;
        if (redo_stack.size() >= kMaxUndo) redo_stack.erase(redo_stack.begin());
        redo_stack.push_back(values);
        values = std::move(undo_stack.back());
        undo_stack.pop_back();
        if (cursor >= count()) cursor = -1;
        repaint(gramsci::LAYER_MAIN);
        emitList();
    }

    void doRedo() {
        if (redo_stack.empty()) return;
        if (undo_stack.size() >= kMaxUndo) undo_stack.erase(undo_stack.begin());
        undo_stack.push_back(values);
        values = std::move(redo_stack.back());
        redo_stack.pop_back();
        if (cursor >= count()) cursor = -1;
        repaint(gramsci::LAYER_MAIN);
        emitList();
    }

    void pressTool(Item id) {
        if (id == Item::Undo) { doUndo(); return; }
        if (id == Item::Redo) { doRedo(); return; }
        const std::vector<float> before = values;
        switch (id) {
            case Item::Draw: tool = Tool::Draw; break;
            case Item::Ramp: tool = Tool::Ramp; break;
            case Item::Smooth: tool = Tool::Smooth; break;
            case Item::Undo:
            case Item::Redo: break;
            case Item::Random: randomize(v_min, v_max); break;
            case Item::Sort:
                // ascending; a second press turns it around
                if (std::is_sorted(values.begin(), values.end())) std::reverse(values.begin(), values.end());
                else std::sort(values.begin(), values.end());
                break;
            case Item::Reset: resetValues(); break;
        }
        if (values != before) pushUndo(before);
        commit(before, true);
    }

    void resetValues() {
        if (fit_list || initial.size() == values.size()) values = initial;
        else
            for (size_t i = 0; i < values.size(); ++i) values[i] = i < initial.size() ? initial[i] : origin();
        resnapAll();
        if (cursor >= count()) cursor = -1;
        hover = -1;
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (!dragging) return;
        const Lay L = lay();
        const int i = indexAt(L, x, y);
        const float v = valueAt(L, x, y);
        const std::vector<float> before = values;
        // a message may have changed the number of bars during the drag
        last_index = std::min(last_index, count() - 1);
        anchor_index = std::min(anchor_index, count() - 1);
        switch (drag_tool) {
            case Tool::Draw: line(last_index, last_value, i, v); break;
            case Tool::Ramp:
                if (snapshot.size() == values.size()) values = snapshot;
                line(anchor_index, anchor_value, i, v);
                break;
            case Tool::Smooth: smooth(std::min(last_index, i) - 1, std::max(last_index, i) + 1, 1); break;
        }
        last_index = i;
        last_value = v;
        hover = i;
        commit(before, true);
    }

    void mouseReleased(float, float, int) {
        if (dragging && values != drag_before) pushUndo(drag_before);
        dragging = false;
        drag_before.clear();
    }

    void mouseMoved(float x, float y, int) {
        const Lay L = lay();
        const bool inside = x >= L.px && x <= L.px + L.pw && y >= L.py && y <= L.py + L.ph;
        const int h = inside ? indexAt(L, x, y) : -1;
        if (h != hover) {
            hover = h;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void onResized(int, int h) {
        if (expanded && h >= 70) expanded_h = h;
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ drawing
    // rectangle given along the index axis (a..b, 0..1) and the value axis (n0..n1, 0..1)
    void fillSpan(gramsci::Graphics& g, const Lay& L, float a, float b, float n0, float n1, float min_px) const {
        if (n1 < n0) std::swap(n0, n1);
        if (horizontal) {
            const float w = std::max(min_px, (n1 - n0) * L.pw);
            const float x = std::clamp(L.px + n0 * L.pw, L.px, L.px + L.pw - w);
            g.fillRect(x, L.py + a * L.ph, w, std::max(1.0f, (b - a) * L.ph));
        } else {
            const float h = std::max(min_px, (n1 - n0) * L.ph);
            const float y = std::clamp(L.py + (1.0f - n1) * L.ph, L.py, L.py + L.ph - h);
            g.fillRect(L.px + a * L.pw, y, std::max(1.0f, (b - a) * L.pw), h);
        }
    }

    // point on screen for an index position and a value position, both 0..1
    void at(const Lay& L, float t, float n, float& x, float& y) const {
        const float pad = valuePad(L);
        n = pad + n * (1.0f - 2.0f * pad);
        x = horizontal ? L.px + n * L.pw : L.px + t * L.pw;
        y = horizontal ? L.py + t * L.ph : L.py + (1.0f - n) * L.ph;
    }

    void drawValues(gramsci::Graphics& g, const Lay& L) const {
        const int n = count();
        const float along = horizontal ? L.ph : L.pw;
        const float slot = along / static_cast<float>(n);
        const float zero = toNorm(origin());

        if (slot < 2.0f) {
            // more bars than pixels: one column per pixel pair, from the lowest to the highest value in it
            const int cols = std::max(1, static_cast<int>(along * 0.5f));
            g.setColor(c_bar);
            for (int c = 0; c < cols; ++c) {
                const int a = c * n / cols, b = std::max(a + 1, (c + 1) * n / cols);
                float mn = 1.0f, mx = 0.0f;
                for (int i = a; i < b && i < n; ++i) {
                    const float v = toNorm(values[static_cast<size_t>(i)]);
                    mn = std::min(mn, v);
                    mx = std::max(mx, v);
                }
                if (style == BarStyle::Bar) { mn = std::min(mn, zero); mx = std::max(mx, zero); }
                fillSpan(g, L, static_cast<float>(c) / cols, static_cast<float>(c + 1) / cols, mn, mx, 1.0f);
            }
            return;
        }

        const float inset = slot >= static_cast<float>(gap) + 2.0f ? static_cast<float>(gap) : 0.0f;
        const float d = 1.0f / static_cast<float>(n);
        if (style == BarStyle::Bar) {
            for (int i = 0; i < n; ++i) {
                const float a = i * d + inset * 0.5f / along, b = (i + 1) * d - inset * 0.5f / along;
                const float v = toNorm(values[static_cast<size_t>(i)]);
                g.setColor(Color::lerp(c_bg, i == cursor ? c_hl : c_bar, i == hover || i == cursor ? 0.75f : 0.5f));
                fillSpan(g, L, a, b, zero, v, 0.0f);
                // the value end stays crisp, also when the bar has no length
                g.setColor(i == cursor ? c_hl : (i == hover ? Color::lerp(c_bar, c_hl, 0.6f) : c_bar));
                const float cap = std::min(2.0f / (horizontal ? L.pw : L.ph), std::abs(v - zero));
                if (v >= zero) fillSpan(g, L, a, b, v - cap, v, 1.5f);
                else fillSpan(g, L, a, b, v, v + cap, 1.5f);
            }
            return;
        }

        gramsci::Path path;
        for (int i = 0; i < n; ++i) {
            const float v = toNorm(values[static_cast<size_t>(i)]);
            float x, y;
            if (style == BarStyle::Step) {
                at(L, i * d, v, x, y);
                if (i == 0) path.moveTo(x, y); else path.lineTo(x, y);
                at(L, (i + 1) * d, v, x, y);
                path.lineTo(x, y);
            } else {
                at(L, (i + 0.5f) * d, v, x, y);
                if (i == 0) path.moveTo(x, y); else path.lineTo(x, y);
            }
        }
        if (style != BarStyle::Point && (style == BarStyle::Step || n > 1)) {
            g.setColor(c_bar);
            g.strokePath(path, 1.6f);
        }
        const float r = std::clamp(slot * 0.3f, 1.5f, 4.0f);
        for (int i = 0; i < n; ++i) {
            const bool mark = i == cursor || i == hover;
            if (style != BarStyle::Point && !mark) continue;
            float x, y;
            at(L, (i + 0.5f) * d, toNorm(values[static_cast<size_t>(i)]), x, y);
            g.setColor(i == cursor ? c_hl : (i == hover ? Color::lerp(c_bar, c_hl, 0.6f) : c_bar));
            g.fillEllipse(x - r, y - r, 2.0f * r, 2.0f * r);
        }
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const Lay L = lay();

        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 6.0f);
        if (!isPlugDataBackend()) {
            g.setColor(c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
        }
        if (!expanded) {
            if (L.headerH > 0.0f) drawHeader(g, L);
            return;
        }

        // lines across the value axis
        for (int i = 1; i <= grid; ++i) {
            const float n = static_cast<float>(i) / static_cast<float>(grid + 1);
            float x0, y0, x1, y1;
            at(L, 0.0f, n, x0, y0);
            at(L, 1.0f, n, x1, y1);
            g.setColor(c_grid.withAlpha(0.45f));
            g.drawLine(x0, y0, x1, y1, 1.0f);
        }

        // the cursor lights its whole slot
        if (cursor >= 0 && cursor < count()) {
            const float d = 1.0f / static_cast<float>(count());
            g.setColor(c_hl.withAlpha(0.18f));
            fillSpan(g, L, cursor * d, (cursor + 1) * d, 0.0f, 1.0f, 0.0f);
        }

        drawValues(g, L);

        // origin line, when it is not an edge of the plot
        const float zero = toNorm(origin());
        if (zero > 0.001f && zero < 0.999f) {
            float x0, y0, x1, y1;
            at(L, 0.0f, zero, x0, y0);
            at(L, 1.0f, zero, x1, y1);
            g.setColor(c_text.withAlpha(0.45f));
            g.drawLine(x0, y0, x1, y1, 1.0f);
        }

        if (L.headerH > 0.0f) drawHeader(g, L);
        if (L.toolH > 0.0f) drawToolbar(g, L);
    }

    void drawHeader(gramsci::Graphics& g, const Lay& L) const {
        const float W = static_cast<float>(width());
        const float cy = L.headerH * 0.5f;
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, L.headerH - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, L.headerH, W - 1.0f, L.headerH, 1.0f);
        }

        // right side: the bar under the pointer, else the cursor, else the range
        const int i = hover >= 0 ? hover : cursor;
        std::string right = (i >= 0 && i < count())
            ? "#" + std::to_string(i) + "  " + formatValue(values[static_cast<size_t>(i)])
            : formatValue(v_min) + " .. " + formatValue(v_max);
        const float rw = textWidth(right, 8.0f);
        std::string title = label + " [" + std::to_string(count()) + "]";
        const float tw = textWidth(title, 8.5f);
        const bool both = tw + rw + 40.0f <= W;
        if (both || i < 0) {
            drawObjectName(g, title, 8.0f, cy, 8.5f, c_text, c_header);
        }
        if (both || i >= 0) {
            g.setColor(i >= 0 ? c_hl : c_text.withAlpha(0.65f));
            drawTextCY(g, right, W - rw - 24.0f, cy, rw + 4.0f, 8.0f);
        }
        g.setColor(c_text.withAlpha(0.75f));
        const float d = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy + d, W - 11.0f, cy - d, 1.4f);
        g.drawLine(W - 11.0f, cy - d, W - 8.0f, cy + d, 1.4f);
    }

    void drawToolbar(gramsci::Graphics& g, const Lay& L) const {
        const float W = static_cast<float>(width());
        g.setColor(c_tool);
        g.fillRoundedRect(1.0f, L.toolY, W - 2.0f, L.toolH, 5.0f);
        const float cy = L.toolY + L.toolH * 0.5f;
        const float fs = 8.0f;
        for (const auto& s : toolSlots()) {
            if (s.id == Item::Undo || s.id == Item::Redo) {
                const bool enabled = (s.id == Item::Undo) ? !undo_stack.empty() : !redo_stack.empty();
                g.setColor(c_tool_ink.withAlpha(enabled ? 0.95f : 0.28f));
                g.drawLucideIcon(s.id == Item::Undo ? "undo-2" : "redo-2",
                                 s.x + (s.w - 12.0f) * 0.5f, cy - 6.0f, 12.0f, 1.4f);
                continue;
            }
            const bool is_tool = s.id == Item::Draw || s.id == Item::Ramp || s.id == Item::Smooth;
            const bool active = is_tool && static_cast<int>(s.id) == static_cast<int>(tool);
            if (active) {
                g.setColor(c_on.withAlpha(0.22f));
                g.fillRoundedRect(s.x, L.toolY + 3.0f, s.w, L.toolH - 6.0f, 3.0f);
            }
            const float tw = textWidth(s.name, fs);
            g.setColor(active ? c_on : c_tool_ink.withAlpha(is_tool ? 0.75f : 1.0f));
            drawTextCY(g, s.name, s.x + (s.w - tw) * 0.5f, cy, tw + 4.0f, fs);
        }
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) {
        repaint(gramsci::LAYER_MAIN);
        emitList();
    }

    void onFloat(int, float f) {
        if (history) { push({f}, true); return; }
        const std::vector<float> before = values;
        std::fill(values.begin(), values.end(), snap(f));
        commit(before, true, true);   // a float in is always a list out
    }

    void onList(int, int argc, t_atom* argv) { setList(argc, argv, true); }

    void setList(int argc, t_atom* argv, bool output) {
        std::vector<float> in;
        for (int i = 0; i < argc; ++i)
            if (argv[i].a_type == A_FLOAT) in.push_back(atom_getfloat(&argv[i]));
        if (in.empty()) return;
        if (history) { push(in, output); return; }
        if (fit_list) setCount(static_cast<int>(in.size()));
        for (size_t i = 0; i < in.size() && i < values.size(); ++i) values[i] = snap(in[i]);
        repaint(gramsci::LAYER_MAIN);
        if (output) emitList();   // a list in is always a list out
    }

    // second inlet: the step cursor
    void onInlet(int idx, t_symbol*, int argc, t_atom* argv) {
        if (idx == 1 && argc >= 1 && argv[0].a_type == A_FLOAT) setCursor(static_cast<int>(atom_getfloat(&argv[0])), true);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        handle(s->s_name, argc, argv, true);
    }

    void handle(const std::string& sel, int argc, t_atom* argv, bool output) {
        auto num = [&](int i, float d = 0.0f) {
            return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d;
        };
        auto word = [&](int i) { return i < argc ? gramsci::AtomValue::fromAtom(argv[i]).raw : std::string(); };
        auto flag = [&](bool now) { return argc == 0 ? !now : num(0, 1.0f) != 0.0f; };
        auto redraw = [&] { repaint(gramsci::LAYER_MAIN); };
        auto color = [&](Color& c) { c = Color::fromParam(argc, argv, c); redraw(); };
        const std::vector<float> before = values;

        if (sel == "set") {                       // values or any other message, without output
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                if (argc == 1 && !history) { std::fill(values.begin(), values.end(), snap(num(0))); redraw(); }
                else setList(argc, argv, false);
            } else if (argc >= 1 && word(0) != "set") {
                handle(word(0), argc - 1, argv + 1, false);
            }
        } else if (sel == "bar" && argc >= 2) {   // bar <i> <value> [value...]
            const int first = static_cast<int>(num(0));
            if (first < 0 || first >= count()) {
                pd_error(this, "gr.multislider: there is no bar %d", first);
                return;
            }
            for (int k = 1; k < argc && first + k - 1 < count(); ++k)
                if (argv[k].a_type == A_FLOAT) values[static_cast<size_t>(first + k - 1)] = snap(num(k));
            commit(before, output);
        } else if (sel == "get" && argc >= 1) {
            const int i = static_cast<int>(num(0));
            if (i < 0 || i >= count()) pd_error(this, "gr.multislider: there is no bar %d", i);
            else emitPair(i, values[static_cast<size_t>(i)]);
        } else if (sel == "push") {
            std::vector<float> in;
            for (int i = 0; i < argc; ++i)
                if (argv[i].a_type == A_FLOAT) in.push_back(num(i));
            push(in, output);
        } else if (sel == "cursor" && argc >= 1) {
            setCursor(static_cast<int>(num(0)), output);
        } else if (sel == "bars" && argc >= 1) {
            setCount(static_cast<int>(num(0, 1.0f)));
            commit(before, output);
        } else if (sel == "range" && argc >= 2) {
            v_min = num(0);
            v_max = num(1);
            resnapAll();
            commit(before, output);
        } else if ((sel == "min" || sel == "max") && argc >= 1) {
            (sel == "min" ? v_min : v_max) = num(0);
            resnapAll();
            commit(before, output);
        } else if (sel == "step" && argc >= 1) {
            step = std::max(0.0f, num(0));
            resnapAll();
            commit(before, output);
        } else if (sel == "origin") {             // origin <v>; without a number: automatic
            auto_origin = !(argc >= 1 && argv[0].a_type == A_FLOAT);
            if (!auto_origin) origin_value = num(0);
            redraw();
        } else if (sel == "random") {
            randomize(argc >= 2 ? num(0) : v_min, argc >= 2 ? num(1) : v_max);
            commit(before, output);
        } else if (sel == "ramp" && argc >= 2) {  // ramp <from> <to> [first [last]]
            const int a = std::clamp(static_cast<int>(num(2, 0.0f)), 0, count() - 1);
            const int b = std::clamp(static_cast<int>(num(3, static_cast<float>(count() - 1))), 0, count() - 1);
            line(a, num(0), b, num(1));
            commit(before, output);
        } else if (sel == "smooth") {
            smooth(0, count() - 1, std::clamp(static_cast<int>(num(0, 1.0f)), 1, 1000));
            commit(before, output);
        } else if (sel == "sort") {               // sort [direction]: negative = descending
            std::sort(values.begin(), values.end());
            if (num(0, 1.0f) < 0.0f) std::reverse(values.begin(), values.end());
            commit(before, output);
        } else if (sel == "reverse") {
            std::reverse(values.begin(), values.end());
            commit(before, output);
        } else if (sel == "rotate") {             // rotate [n]: positive moves toward higher numbers
            int k = static_cast<int>(num(0, 1.0f)) % count();
            if (k < 0) k += count();
            std::rotate(values.begin(), values.end() - k, values.end());
            commit(before, output);
        } else if (sel == "invert") {             // mirrored inside the range
            for (auto& v : values) v = snap(v_min + v_max - v);
            commit(before, output);
        } else if ((sel == "add" || sel == "mul") && argc >= 1) {
            for (auto& v : values) v = snap(sel == "add" ? v + num(0) : v * num(0));
            commit(before, output);
        } else if (sel == "normalize") {          // stretches the values over the whole range
            const auto mm = std::minmax_element(values.begin(), values.end());
            const float a = *mm.first, b = *mm.second;
            if (b > a)
                for (auto& v : values) v = snap(lo() + (v - a) / (b - a) * (hi() - lo()));
            commit(before, output);
        } else if (sel == "reset") {
            resetValues();
            commit(before, output);
        } else if (sel == "read" && argc >= 1) {
            if (readArray(word(0))) { redraw(); if (output) emitList(); }
        } else if (sel == "write" && argc >= 1) {
            writeArray(word(0));
        } else if (sel == "style" && argc >= 1) {
            style = static_cast<BarStyle>(gramsci::choiceIndex(argc, argv, {"bar", "line", "point", "step"}, static_cast<int>(style)));
            redraw();
        } else if (sel == "tool" && argc >= 1) {
            tool = static_cast<Tool>(gramsci::choiceIndex(argc, argv, {"draw", "ramp", "smooth"}, static_cast<int>(tool)));
            redraw();
        } else if (sel == "horizontal") { horizontal = flag(horizontal); redraw(); }
        else if (sel == "history") { history = flag(history); redraw(); }
        else if (sel == "fit") { fit_list = flag(fit_list); }
        else if (sel == "gap" && argc >= 1) { gap = std::clamp(static_cast<int>(num(0)), 0, 40); redraw(); }
        else if (sel == "grid" && argc >= 1) { grid = std::clamp(static_cast<int>(num(0)), 0, 100); redraw(); }
        else if (sel == "header") { show_header = flag(show_header); if (!show_header && !expanded) setExpanded(true); redraw(); }
        else if (sel == "collapsed") { setExpanded(!(argc == 0 ? expanded : atom_getfloat(&argv[0]) != 0.0f)); }
        else if (sel == "expanded") { setExpanded(argc == 0 ? !expanded : atom_getfloat(&argv[0]) != 0.0f); }
        else if (sel == "toolbar") { show_toolbar = flag(show_toolbar); redraw(); }
        else if (sel == "undo") doUndo();
        else if (sel == "redo") doRedo();
        else if (sel == "label") { label = gramsci::atomsToText(argc, argv); redraw(); }
        else if ((sel == "fps" || sel == "guifps") && argc >= 1) { fps = std::clamp(num(0, 30.0f), 1.0f, 120.0f); setGuiFps(fps); }
        else if (sel == "size" && argc >= 2) { setSize(num(0), num(1)); }
        else if (sel == "dark") { dark_theme = flag(dark_theme); clearThemeName(); applyPalette(dark_theme); redraw(); }
        else if (sel == "bgcolor") color(c_bg);
        else if (sel == "barcolor" || sel == "accent") color(c_bar);
        else if (sel == "hlcolor") color(c_hl);
        else if (sel == "textcolor") color(c_text);
        else if (sel == "gridcolor") color(c_grid);
        else pd_error(this, "gr.multislider: no method for '%s'", sel.c_str());
    }

    // ------------------------------------------------------------------ properties
    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        Atoms a;
        for (const float v : values) a.f(v);
        w.msg("values", a);
    }
    void restoreState(const char* s, int argc, t_atom* argv) {
        if (std::string(s) != "values" || argc < 1) return;
        setCount(argc);
        for (int i = 0; i < count() && i < argc; ++i) values[static_cast<size_t>(i)] = atom_getfloat(&argv[i]);
    }
    bool savesProperty(const std::string& m) const { return m != "set_bars"; }
    void presetOutput() { emitList(); }

    void declareProperties(PropertyBuilder& b) {
        b.section("Values");
        b.addInt("Number of bars", "set_bars", count(), 1, kMaxBars);
        b.addFloat("Minimum", "set_min", v_min);
        b.addFloat("Maximum", "set_max", v_max);
        b.addFloat("Step (0 = continuous)", "set_step", step, 0.0f, 1e6f);
        b.addBool("Automatic origin", "set_autoorigin", auto_origin);
        b.addFloat("Origin", "set_origin", origin());
        b.addBool("History (floats scroll in)", "set_history", history);
        b.addBool("A list sets the number of bars", "set_fit", fit_list);

        b.section("View");
        b.addText("Label", "set_label", label.c_str());
        b.addCombo("Style", "set_style", static_cast<int>(style), {"bar", "line", "point", "step"});
        b.addCombo("Drag tool", "set_tool", static_cast<int>(tool), {"draw", "ramp", "smooth"});
        b.addBool("Horizontal", "set_horizontal", horizontal);
        b.addInt("Gap", "set_gap", gap, 0, 40);
        b.addInt("Grid lines", "set_grid", grid, 0, 100);
        b.addBool("Header", "set_header", show_header);
        b.addBool("Collapsed", "set_collapsed", !expanded);
        b.addBool("Tool bar", "set_toolbar", show_toolbar);
        b.addFloat("GUI fps", "set_fps", fps, 1.0f, 120.0f);

        b.section("Colors");
        themeProperty(b);
        b.addBool("Dark theme", "set_dark", dark_theme);
        b.addColor("Background", "set_bgcolor", c_bg.toHex().c_str());
        b.addColor("Bars", "set_barcolor", c_bar.toHex().c_str());
        b.addColor("Highlight", "set_hlcolor", c_hl.toHex().c_str());
        b.addColor("Text", "set_textcolor", c_text.toHex().c_str());
        b.addColor("Grid", "set_gridcolor", c_grid.toHex().c_str());
    }

    // silent: the 0.9.3 native panel calls this from the interface thread, so nothing goes to the outlets
    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || std::string(method).rfind("set_", 0) != 0) return;
        const std::string m = std::string(method).substr(4);
        gramsci::StateLock lk(stateMutex());
        if (m == "label") { label = gramsci::atomsToText(argc, argv); return; }
        if (argc < 1) return;
        const float v = atom_getfloat(&argv[0]);
        if (m == "autoorigin") {
            if (v == 0.0f && auto_origin) origin_value = origin();
            auto_origin = v != 0.0f;
        } else if (m == "origin") {
            // an unchanged field must not turn the automatic origin off
            if (std::abs(v - origin()) < 1e-6f) return;
            auto_origin = false;
            origin_value = v;
        } else if (m == "dark") {
            dark_theme = v != 0.0f;
            clearThemeName();
            applyPalette(dark_theme);
        } else {
            handle(m, argc, argv, false);   // the others are the message of the same name
        }
    }
};

extern "C" void setup_gr0x2emultislider(void) {
    GrMultislider::registerClass("gr.multislider");
}
