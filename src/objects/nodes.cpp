/**
 * @file nodes.cpp
 * @brief gr.nodes: interpolation space with any number of nodes, each with a circular zone of influence
 *
 * A cursor moves over the plane; every node whose circle contains it gets a weight that grows from 0 at the edge
 * to 1 at the center. The weights drive presets, mixes or any set of parameters. Coordinates: 0..1, y upwards.
 */

#include "gramsci.hpp"
#include "gr_plane.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {
namespace plane = gramsci::plane;
constexpr int kMaxNodes = 128;
}

class GrNodes : public gramsci::Object<GrNodes> {
public:
    using Color = gramsci::Color;
    using Point = plane::Point;

    enum OutletIdx { OutWeights = 0, OutEach = 1, OutInfo = 2 };
    enum class Drag { None, Cursor, Node, Radius, FieldX, FieldY, FieldR, FieldCurve };
    enum Item { Prev, Readout, Next, FieldX, FieldY, FieldR, FieldCurve, Norm, Lock, Add, Remove };

    std::vector<Point> nodes;
    std::vector<Point> initial_nodes;
    Point cursor{0.5f, 0.5f, 0.0f, ""};
    Point initial_cursor;
    int selected = 0;
    bool normalize = false;
    float curve = 1.0f;          // exponent of the fall off
    bool lock = false;           // nodes fixed: the mouse only moves the cursor
    bool show_values = true;
    float fps = 30.0f;
    plane::Style st;
    std::string declared_nodes;

    Drag drag = Drag::None;
    Point drag_start;
    int drag_index = 0;
    float press_x = 0.0f, press_y = 0.0f, drag_factor = 1.0f;
    plane::Hit hover;
    plane::ClickTimer clicks;

    t_clock* output_clock = nullptr;
    int pending_clear = 0;

    ~GrNodes() {
        if (output_clock) clock_free(output_clock);
    }

    void onTheme(const gramsci::theme::Theme& t) { st.theme(t); }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        int n = static_cast<int>(p.getPositionalFloat(0, 3.0f));
        n = static_cast<int>(p.getFloat("nodes", static_cast<float>(n)));
        nodes = ring(std::clamp(n, 1, kMaxNodes));
        const auto state = p.getValues("nodepos positions");
        if (!state.empty()) parseNodes(state, nodes);
        const auto cur = p.getFloatList("cursor");
        if (cur.size() >= 2) { cursor.x = clamp01(cur[0]); cursor.y = clamp01(cur[1]); }
        selected = std::clamp(static_cast<int>(p.getFloat("select", 0.0f)), 0, count() - 1);
        normalize = p.getBool("normalize norm", false);
        curve = std::clamp(p.getFloat("curve", 1.0f), 0.05f, 20.0f);
        lock = p.getBool("lock", false);
        show_values = p.getBool("values", true);
        fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);
        initial_nodes = nodes;
        initial_cursor = cursor;

        const float size = p.getFloat("size", 0.0f);
        const float w = p.getFloat("width w", size > 0.0f ? size : 300.0f);
        setSize(w, p.getFloat("height h", size > 0.0f ? size : w + 40.0f));
        st.expandedH = std::max(height(), 80);
        if (!st.expanded) setSize(width(), static_cast<int>(plane::kHeaderH));
        setResizable(true, 80, static_cast<int>(plane::kHeaderH), false);

        st.palette(p.getBool("dark", true) && !p.getBool("light", false));
        st.label = "gr.nodes";
        st.flagsFrom(p);
        useTheme(p);
        if (st.colorsFrom(p)) markManualColors();

        output_clock = clock_new(this, reinterpret_cast<t_method>(&GrNodes::onOutputClock));
        createInlets(3);
        createOutlets(3);
    }

    // ------------------------------------------------------------------ model
    static float clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }
    int count() const { return static_cast<int>(nodes.size()); }

    // n nodes around the center, the first one on top
    static std::vector<Point> ring(int n) {
        std::vector<Point> v;
        for (int i = 0; i < n; ++i) {
            const float a = 2.0f * plane::kPi * static_cast<float>(i) / static_cast<float>(n);
            Point p;
            p.x = std::round((0.5f + (n > 1 ? 0.24f * std::sin(a) : 0.0f)) * 1000.0f) / 1000.0f;
            p.y = std::round((0.5f + (n > 1 ? 0.24f * std::cos(a) : 0.0f)) * 1000.0f) / 1000.0f;
            p.r = n <= 6 ? 0.3f : std::max(0.1f, 1.8f / static_cast<float>(n));
            v.push_back(p);
        }
        return v;
    }

    // <x> <y> <radius> ...
    bool parseNodes(const std::vector<gramsci::AtomValue>& in, std::vector<Point>& out) {
        bool numbers = in.size() >= 3 && in.size() % 3 == 0;
        for (const auto& a : in) numbers = numbers && !a.is_symbol;
        if (!numbers) {
            pd_error(this, "gr.nodes: nodes takes a number, or triples of x, y and radius");
            return false;
        }
        std::vector<Point> v;
        for (size_t i = 0; i + 2 < in.size() && static_cast<int>(v.size()) < kMaxNodes; i += 3) {
            Point p;
            if (v.size() < out.size()) p.name = out[v.size()].name;
            p.x = clamp01(in[i].f);
            p.y = clamp01(in[i + 1].f);
            p.r = std::clamp(in[i + 2].f, 0.0f, 2.0f);
            v.push_back(p);
        }
        out = v;
        return true;
    }

    std::string nodeText() const {
        std::string s;
        char b[96];
        for (const auto& p : nodes) {
            std::snprintf(b, sizeof b, "%s%g %g %g", s.empty() ? "" : " ", static_cast<double>(p.x), static_cast<double>(p.y),
                          static_cast<double>(p.r));
            s += b;
        }
        return s;
    }

    std::vector<float> weights() const {
        std::vector<float> w(nodes.size(), 0.0f);
        double sum = 0.0;
        for (size_t i = 0; i < nodes.size(); ++i) {
            const float d = std::hypot(cursor.x - nodes[i].x, cursor.y - nodes[i].y);
            if (d < nodes[i].r) w[i] = std::pow(1.0f - d / nodes[i].r, curve);
            sum += w[i];
        }
        if (normalize && sum > 0.0)
            for (auto& v : w) v = static_cast<float>(v / sum);
        return w;
    }

    // ------------------------------------------------------------------ output
    // right to left: one message per node, then the whole list. Nodes that no longer exist (up to `upto`) get 0
    void emitWeights(int upto = 0) {
        const std::vector<float> w = weights();
        const int n = std::max(count(), upto);
        for (int i = 0; i < n; ++i) {
            t_atom a[2];
            SETFLOAT(&a[0], static_cast<t_float>(i));
            SETFLOAT(&a[1], i < static_cast<int>(w.size()) ? w[static_cast<size_t>(i)] : 0.0f);
            outletList(OutEach, 2, a);
        }
        std::vector<t_atom> a(w.size());
        for (size_t i = 0; i < w.size(); ++i) SETFLOAT(&a[i], w[i]);
        outletList(OutWeights, static_cast<int>(a.size()), a.data());
    }

    void emitCursor() {
        t_atom a[2];
        SETFLOAT(&a[0], cursor.x);
        SETFLOAT(&a[1], cursor.y);
        outletAnything(OutInfo, gensym("cursor"), 2, a);
    }

    void emitSelect() {
        t_atom a;
        SETFLOAT(&a, static_cast<t_float>(selected));
        outletAnything(OutInfo, gensym("select"), 1, &a);
    }

    void emitNode(int i) {
        if (i < 0 || i >= count()) return;
        const Point p = nodes[static_cast<size_t>(i)];
        t_atom a[4];
        SETFLOAT(&a[0], static_cast<t_float>(i));
        SETFLOAT(&a[1], p.x);
        SETFLOAT(&a[2], p.y);
        SETFLOAT(&a[3], p.r);
        outletAnything(OutInfo, gensym("node"), 4, a);
    }

    void redraw() { repaint(gramsci::LAYER_MAIN); }

    void moveCursor(float x, float y, bool output) {
        x = clamp01(x);
        y = clamp01(y);
        if (x == cursor.x && y == cursor.y) return;
        cursor.x = x;
        cursor.y = y;
        redraw();
        if (!output) return;
        emitCursor();
        emitWeights();
    }

    void modify(int i, Point p, bool output) {
        if (i < 0 || i >= count()) return;
        p.x = clamp01(p.x);
        p.y = clamp01(p.y);
        p.r = std::clamp(p.r, 0.0f, 2.0f);
        Point& old = nodes[static_cast<size_t>(i)];
        const bool geometry = p.x != old.x || p.y != old.y || p.r != old.r;
        if (!geometry && p.name == old.name) return;
        old = p;
        redraw();
        if (!output || !geometry) return;
        emitNode(i);
        emitWeights();
    }

    void listChanged(int old_count, bool output) {
        selected = std::clamp(selected, 0, count() - 1);
        hover = {};
        redraw();
        if (!output) return;
        t_atom a;
        SETFLOAT(&a, static_cast<t_float>(count()));
        outletAnything(OutInfo, gensym("count"), 1, &a);
        emitSelect();
        emitWeights(old_count);
    }

    void select(int i, bool output) {
        i = std::clamp(i, 0, count() - 1);
        const bool changed = i != selected;
        selected = i;
        redraw();
        if (output && changed) emitSelect();
    }

    void addNode(const Point& p, bool output) {
        if (count() >= kMaxNodes) {
            pd_error(this, "gr.nodes: at most %d nodes", kMaxNodes);
            return;
        }
        const int old = count();
        Point q = p;
        q.x = clamp01(q.x);
        q.y = clamp01(q.y);
        nodes.push_back(q);
        selected = count() - 1;
        listChanged(old, output);
    }

    void removeNode(int i, bool output) {
        if (count() <= 1 || i < 0 || i >= count()) return;
        const int old = count();
        nodes.erase(nodes.begin() + i);
        if (selected > i) --selected;
        listChanged(old, output);
    }

    void setCount(int n, bool output) {
        n = std::clamp(n, 1, kMaxNodes);
        const int old = count();
        if (n == old) return;
        if (n < old) nodes.resize(static_cast<size_t>(n));
        else {
            const auto fill = ring(n);
            for (int i = old; i < n; ++i) nodes.push_back(fill[static_cast<size_t>(i)]);
        }
        listChanged(old, output);
    }

    // ------------------------------------------------------------------ geometry
    plane::Layout lay() const {
        return plane::layout(static_cast<float>(width()), static_cast<float>(height()), st, 0.0f, 0.0f, 1.0f);
    }

    std::vector<plane::Slot> barSlots() const {
        auto tw = [&](const char* s) { return textWidth(s, 8.0f) + 6.0f; };
        const std::vector<plane::SlotSpec> left = {
            {Prev, 11.0f, 0.0f}, {Readout, textWidth("00/00", 8.0f) + 4.0f, 0.0f}, {Next, 11.0f, 0.0f},
            {FieldX, tw("x 0.00"), 4.0f}, {FieldY, tw("y 0.00"), 1.0f}, {FieldR, tw("r 0.00"), 3.0f},
            {FieldCurve, tw("c 0.0"), 1.0f}, {Norm, tw("norm"), 3.0f}, {Lock, tw("lock"), 1.0f}};
        const std::vector<plane::SlotSpec> right = {{Add, 14.0f, 6.0f}, {Remove, 14.0f, 0.0f}};
        return plane::barLayout(static_cast<float>(width()), left, right);
    }

    bool hitCursor(const plane::Layout& L, float x, float y) const {
        return std::hypot(x - L.sx(cursor.x), y - L.sy(cursor.y)) <= 8.0f;
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        const plane::Layout L = lay();
        const bool shift = (mods & 1) != 0;
        const bool alt = plane::altDown(mods, isPlugDataBackend());
        const bool dbl = clicks.press(x, y);
        press_x = x;
        press_y = y;
        drag = Drag::None;
        drag_factor = shift ? 0.2f : 1.0f;

        if (L.headerH > 0.0f && y <= L.headerH) {
            const float W = static_cast<float>(width());
            if (!st.expanded || plane::inCollapseBtn(W, x)) {
                plane::setExpanded(*this, st, !st.expanded);
            } else if (x >= W - textWidth("norm", 7.5f) - 28.0f) {
                setNormalize(!normalize, true);
            }
            return;
        }
        if (L.barH > 0.0f && y >= L.barY) {
            pressBar(x, dbl);
            return;
        }

        const plane::Hit h = lock ? plane::Hit{} : plane::hit(nodes, L, x, y, selected);
        // the cursor wins over the node under it; Shift reaches the node
        const bool on_cursor = hitCursor(L, x, y) && !(shift && h.index >= 0);
        if (!on_cursor && h.part == plane::Part::Body) {
            if (alt) { removeNode(h.index, true); return; }
            select(h.index, true);
            if (dbl) {   // double click: the cursor goes to the node
                moveCursor(nodes[static_cast<size_t>(selected)].x, nodes[static_cast<size_t>(selected)].y, true);
                return;
            }
            drag = Drag::Node;
            drag_factor = 1.0f;
        } else if (!on_cursor && h.part == plane::Part::Edge) {
            select(h.index, true);
            drag = Drag::Radius;
        } else {
            if (dbl && !on_cursor && !lock) {
                Point p;
                p.x = L.wx(x);
                p.y = L.wy(y);
                p.r = nodes[static_cast<size_t>(selected)].r;
                addNode(p, true);
                return;
            }
            drag = Drag::Cursor;
            drag_factor = 1.0f;
            if (!on_cursor) moveCursor(L.wx(x), L.wy(y), true);
            drag_start = cursor;
            press_x = L.sx(cursor.x);
            press_y = L.sy(cursor.y);
            return;
        }
        drag_index = selected;
        drag_start = nodes[static_cast<size_t>(selected)];
    }

    void pressBar(float x, bool dbl) {
        const int item = plane::slotAt(barSlots(), x);
        drag_index = selected;
        drag_start = nodes[static_cast<size_t>(selected)];
        switch (item) {
            case Prev: select((selected + count() - 1) % count(), true); break;
            case Next: select((selected + 1) % count(), true); break;
            case FieldX: drag = Drag::FieldX; drag_start = cursor; break;
            case FieldY: drag = Drag::FieldY; drag_start = cursor; break;
            case FieldR: drag = Drag::FieldR; break;
            case FieldCurve:
                if (dbl) setCurve(1.0f, true);
                else { drag = Drag::FieldCurve; drag_start.r = curve; }
                break;
            case Norm: setNormalize(!normalize, true); break;
            case Lock: lock = !lock; hover = {}; redraw(); break;
            case Add: {
                Point p = cursor;
                p.r = drag_start.r;
                addNode(p, true);
                break;
            }
            case Remove: removeNode(selected, true); break;
            default: break;
        }
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (drag == Drag::None) return;
        const plane::Layout L = lay();
        const float dx = (x - press_x) / L.scale() * drag_factor, dy = -(y - press_y) / L.scale() * drag_factor;
        const float up = ((x - press_x) - (y - press_y)) * drag_factor;   // fields: up and right increase
        switch (drag) {
            case Drag::Cursor: moveCursor(drag_start.x + dx, drag_start.y + dy, true); return;
            case Drag::FieldX: moveCursor(drag_start.x + up * 0.005f, cursor.y, true); return;
            case Drag::FieldY: moveCursor(cursor.x, drag_start.y + up * 0.005f, true); return;
            case Drag::FieldCurve: setCurve(drag_start.r * std::exp(up * 0.015f), true); return;
            default: break;
        }
        if (drag_index < 0 || drag_index >= count()) return;
        Point p = nodes[static_cast<size_t>(drag_index)];
        if (drag == Drag::Node) {
            p.x = drag_start.x + dx;
            p.y = drag_start.y + dy;
        } else if (drag == Drag::Radius) {
            p.r = std::hypot(L.wx(x) - p.x, L.wy(y) - p.y);
        } else if (drag == Drag::FieldR) {
            p.r = drag_start.r + up * 0.005f;
        }
        modify(drag_index, p, true);
    }

    void mouseReleased(float, float, int) { drag = Drag::None; }

    void mouseMoved(float x, float y, int) {
        const plane::Layout L = lay();
        plane::Hit h;
        const bool in = (L.headerH <= 0.0f || y > L.headerH) && (L.barH <= 0.0f || y < L.barY);
        if (in && !lock && !hitCursor(L, x, y)) h = plane::hit(nodes, L, x, y, selected);
        if (h.index != hover.index || h.part != hover.part) {
            hover = h;
            redraw();
        }
    }

    void onResized(int, int h) {
        if (st.expanded && h >= 80) st.expandedH = h;
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const plane::Layout L = lay();
        plane::drawFrame(g, W, H, st, !isPlugDataBackend());
        if (!st.expanded) {
            if (L.headerH > 0.0f) {
                std::string title = st.label + " [" + std::to_string(count()) + "]";
                if (lock) title += " locked";
                plane::drawHeader(*this, g, L, st, W, title, normalize ? "norm" : "raw");
            }
            return;
        }
        plane::gridCartesian(g, L, st, 0.25f);

        const std::vector<float> w = weights();
        for (int i = 0; i < count(); ++i)
            plane::drawZone(g, L, st, nodes[static_cast<size_t>(i)], st.of(i), i == selected && !lock,
                            hover.part == plane::Part::Edge && hover.index == i, w[static_cast<size_t>(i)]);
        // a line to every node that is sounding, as strong as its weight
        for (int i = 0; i < count(); ++i) {
            const float v = std::min(1.0f, w[static_cast<size_t>(i)]);
            if (v <= 0.0f) continue;
            g.setColor(Color::lerp(st.bg, st.of(i), 0.35f + 0.65f * v));
            g.drawLine(L.sx(cursor.x), L.sy(cursor.y), L.sx(nodes[static_cast<size_t>(i)].x),
                       L.sy(nodes[static_cast<size_t>(i)].y), 1.0f + 2.0f * v);
        }
        for (int k = 0; k < count(); ++k) {
            const int i = (selected + 1 + k) % count();
            const Point& p = nodes[static_cast<size_t>(i)];
            plane::drawHandle(*this, g, L, st, p, i, st.of(i), i == selected && !lock,
                              hover.part == plane::Part::Body && hover.index == i);
            if (show_values && w[static_cast<size_t>(i)] > 0.0f && L.side >= 120.0f) {
                char s[16];
                std::snprintf(s, sizeof s, "%.2f", static_cast<double>(w[static_cast<size_t>(i)]));
                const float tw = textWidth(s, 7.0f);
                g.setColor(st.text);
                drawTextCY(g, s, L.sx(p.x) - tw * 0.5f, L.sy(p.y) - plane::kHandle - 6.0f, tw + 4.0f, 7.0f);
            }
        }
        // cursor
        {
            const float cx = L.sx(cursor.x), cy = L.sy(cursor.y);
            g.setColor(st.hl);
            g.strokeEllipse(cx - 5.0f, cy - 5.0f, 10.0f, 10.0f, 1.6f);
            g.drawLine(cx - 9.0f, cy, cx - 3.0f, cy, 1.4f);
            g.drawLine(cx + 3.0f, cy, cx + 9.0f, cy, 1.4f);
            g.drawLine(cx, cy - 9.0f, cx, cy - 3.0f, 1.4f);
            g.drawLine(cx, cy + 3.0f, cx, cy + 9.0f, 1.4f);
        }

        if (L.headerH > 0.0f) {
            std::string title = st.label + " [" + std::to_string(count()) + "]";
            if (lock) title += " locked";
            plane::drawHeader(*this, g, L, st, W, title, normalize ? "norm" : "raw");
        }
        if (L.barH > 0.0f) drawBarItems(g, L);
    }

    void drawBarItems(gramsci::Graphics& g, const plane::Layout& L) {
        plane::drawBar(g, L, st, static_cast<float>(width()));
        const Color ink = st.barInk;
        const Color off = ink.withAlpha(0.4f);
        char s[32];
        auto field = [&](const plane::Slot& slot, const char* fmt, float v) {
            std::snprintf(s, sizeof s, fmt, static_cast<double>(v));
            plane::barText(*this, g, L, slot, s, ink);
        };
        for (const auto& slot : barSlots()) {
            switch (slot.id) {
                case Prev: plane::barIcon(g, L, slot, "chevron-left", 11.0f, ink.withAlpha(0.85f)); break;
                case Next: plane::barIcon(g, L, slot, "chevron-right", 11.0f, ink.withAlpha(0.85f)); break;
                case Readout:
                    plane::barText(*this, g, L, slot, std::to_string(selected) + "/" + std::to_string(count()), ink);
                    break;
                case FieldX: field(slot, "x %.2f", cursor.x); break;
                case FieldY: field(slot, "y %.2f", cursor.y); break;
                case FieldR: field(slot, "r %.2f", nodes[static_cast<size_t>(selected)].r); break;
                case FieldCurve: field(slot, "c %.1f", curve); break;
                case Norm: plane::barText(*this, g, L, slot, "norm", normalize ? st.hl : off); break;
                case Lock: plane::barText(*this, g, L, slot, "lock", lock ? st.hl : off); break;
                case Add: plane::barIcon(g, L, slot, "plus", 13.0f, ink.withAlpha(count() < kMaxNodes ? 0.85f : 0.3f)); break;
                case Remove: plane::barIcon(g, L, slot, "trash-2", 12.0f, ink.withAlpha(count() > 1 ? 0.85f : 0.3f)); break;
                default: break;
            }
        }
    }

    // ------------------------------------------------------------------ messages
    void setNormalize(bool on, bool output) {
        if (on == normalize) return;
        normalize = on;
        redraw();
        if (output) emitWeights();
    }

    void setCurve(float c, bool output) {
        c = std::clamp(c, 0.05f, 20.0f);
        if (c == curve) return;
        curve = c;
        redraw();
        if (output) emitWeights();
    }

    static void onOutputClock(GrNodes* self) {
        gramsci::StateLock lk(self->stateMutex());
        const int upto = self->pending_clear;
        self->pending_clear = 0;
        self->emitWeights(upto);
    }

    void onBang(int) {
        redraw();
        emitWeights();
    }

    // x y of the cursor
    void onList(int, int argc, t_atom* argv) {
        if (argc >= 2) moveCursor(atom_getfloat(&argv[0]), atom_getfloat(&argv[1]), true);
    }

    void onFloat(int, float f) { select(static_cast<int>(f), true); }

    // inlets 1 and 2: cursor x and y
    void onInlet(int idx, t_symbol*, int argc, t_atom* argv) {
        if (idx < 1 || idx > 2 || argc < 1 || argv[0].a_type != A_FLOAT) return;
        const float v = atom_getfloat(&argv[0]);
        moveCursor(idx == 1 ? v : cursor.x, idx == 2 ? v : cursor.y, true);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (s) handle(s->s_name, argc, argv, true);
    }

    void handle(const std::string& sel, int argc, t_atom* argv, bool output) {
        std::vector<gramsci::AtomValue> words;
        for (int i = 0; i < argc; ++i) words.push_back(gramsci::AtomValue::fromAtom(argv[i]));
        auto num = [&](int i, float d = 0.0f) {
            return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d;
        };
        auto flag = [&](bool now) { return argc == 0 ? !now : num(0, 1.0f) != 0.0f; };
        auto index = [&]() {
            const int i = static_cast<int>(num(0, -1.0f));
            if (i < 0 || i >= count()) pd_error(this, "gr.nodes: there is no node %d", i);
            return (i < 0 || i >= count()) ? -1 : i;
        };

        if (sel == "set") {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && words[0].raw != "set") handle(words[0].raw, argc - 1, argv + 1, false);
            else if (argc >= 2) moveCursor(num(0), num(1), false);
        } else if (sel == "cursor" && argc >= 2) {
            moveCursor(num(0), num(1), output);
        } else if (sel == "node" && argc >= 3) {
            const int i = index();
            if (i < 0) return;
            Point p = nodes[static_cast<size_t>(i)];
            p.x = num(1);
            p.y = num(2);
            p.r = num(3, p.r);
            modify(i, p, output);
        } else if (sel == "radius" && argc >= 2) {
            const int i = index();
            if (i < 0) return;
            Point p = nodes[static_cast<size_t>(i)];
            p.r = num(1);
            modify(i, p, output);
        } else if (sel == "name" && argc >= 1) {
            const int i = index();
            if (i < 0) return;
            Point p = nodes[static_cast<size_t>(i)];
            p.name = gramsci::atomsToText(argc - 1, argv + 1);
            modify(i, p, output);
        } else if (sel == "add") {
            Point p = cursor;
            if (argc >= 2) { p.x = num(0); p.y = num(1); }
            p.r = std::clamp(num(2, nodes[static_cast<size_t>(selected)].r), 0.0f, 2.0f);
            p.name.clear();
            addNode(p, output);
        } else if (sel == "remove") {
            removeNode(argc >= 1 ? static_cast<int>(num(0)) : selected, output);
        } else if (sel == "nodes" && argc >= 1) {
            if (argc == 1) setCount(static_cast<int>(num(0, 1.0f)), output);
            else {
                const int old = count();
                if (parseNodes(words, nodes)) listChanged(old, output);
            }
        } else if (sel == "reset") {
            const int old = count();
            nodes = initial_nodes;
            cursor = initial_cursor;
            listChanged(old, output);
        } else if (sel == "select" && argc >= 1) {
            select(static_cast<int>(num(0, 0.0f)), output);
        } else if (sel == "normalize") {
            setNormalize(flag(normalize), output);
        } else if (sel == "curve" && argc >= 1) {
            setCurve(num(0, 1.0f), output);
        } else if (sel == "lock") {
            lock = flag(lock);
            hover = {};
            redraw();
        } else if (sel == "values") {
            show_values = flag(show_values);
            redraw();
        } else if (sel == "dump") {
            std::vector<t_atom> a(nodes.size() * 3);
            for (size_t i = 0; i < nodes.size(); ++i) {
                SETFLOAT(&a[i * 3], nodes[i].x);
                SETFLOAT(&a[i * 3 + 1], nodes[i].y);
                SETFLOAT(&a[i * 3 + 2], nodes[i].r);
            }
            outletAnything(OutInfo, gensym("nodes"), static_cast<int>(a.size()), a.data());
        } else if (sel == "size" && argc >= 2) {
            setSize(num(0), num(1));
        } else if ((sel == "fps" || sel == "guifps") && argc >= 1) {
            fps = std::clamp(num(0, 30.0f), 1.0f, 120.0f);
            setGuiFps(fps);
        } else if (sel == "dark") {
            clearThemeName();
            st.palette(flag(st.dark));
            redraw();
        } else if (sel == "collapsed") {
            const bool col = argc == 0 ? st.expanded : atom_getfloat(&argv[0]) != 0.0f;
            plane::setExpanded(*this, st, !col);
            return;
        } else if (sel == "expanded") {
            const bool exp = argc == 0 ? !st.expanded : atom_getfloat(&argv[0]) != 0.0f;
            plane::setExpanded(*this, st, exp);
            return;
        } else if (st.message(sel, argc, argv)) {
            redraw();
        } else {
            pd_error(this, "gr.nodes: no method for '%s'", sel.c_str());
        }
    }

    // ------------------------------------------------------------------ properties
    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        Atoms a;
        a.s("nodes");
        for (const auto& p : nodes) a.f(p.x).f(p.y).f(p.r);
        w.msg("set", a);
        for (size_t i = 0; i < nodes.size(); ++i) {
            Atoms n;
            n.s("name").f(static_cast<float>(i)).words(nodes[i].name);
            w.msg("set", n);
        }
        w.msg("set", {cursor.x, cursor.y});
        w.msg("set", Atoms().s("select").f(static_cast<float>(selected)));
    }
    int nodes_before_recall = 0;
    void presetBegin() { nodes_before_recall = count(); }
    void presetOutput() { listChanged(nodes_before_recall, true); }      // count, selection and weights
    bool savesProperty(const std::string& m) const {
        return m != "set_nodepos" && m != "set_count" && m != "set_select" && m != "set_cursorx" && m != "set_cursory";
    }

    std::string propertyArgName(const std::string& m) const {
        if (m == "set_count") return "nodes";
        if (m == "set_nodepos" || m == "set_select" || m == "set_cursorx" || m == "set_cursory") return "";
        return m.rfind("set_", 0) == 0 ? m.substr(4) : m;
    }

    void declareProperties(PropertyBuilder& b) {
        if (!b.state) declared_nodes = nodeText();
        b.section("Nodes");
        b.addText("Nodes (x y radius)", "set_nodepos", declared_nodes.c_str());
        b.addInt("Number of nodes", "set_count", count(), 1, kMaxNodes);
        b.addInt("Selected node", "set_select", selected, 0, kMaxNodes - 1);
        b.addBool("Lock nodes", "set_lock", lock);

        b.section("Weights");
        b.addBool("Normalize (sum = 1)", "set_normalize", normalize);
        b.addFloat("Curve", "set_curve", curve, 0.05f, 20.0f);
        b.addFloat("Cursor x", "set_cursorx", cursor.x, 0.0f, 1.0f);
        b.addFloat("Cursor y", "set_cursory", cursor.y, 0.0f, 1.0f);

        b.section("View");
        b.addText("Label", "set_label", st.label.c_str());
        b.addBool("Show weights", "set_values", show_values);
        b.addBool("Header", "set_header", st.showHeader);
        b.addBool("Collapsed", "set_collapsed", !st.expanded);
        b.addBool("Control bar", "set_bar", st.showBar);
        b.addFloat("GUI fps", "set_fps", fps, 1.0f, 120.0f);

        b.section("Colors");
        themeProperty(b);
        st.colorProperties(b);
    }

    // The 0.9.3 native panel calls this from the interface thread: the outputs go through a clock
    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || std::string(method).rfind("set_", 0) != 0) return;
        const std::string m = std::string(method).substr(4);
        gramsci::StateLock lk(stateMutex());
        if (m == "label") { st.label = gramsci::atomsToText(argc, argv); return; }
        if (argc < 1) return;
        const int old = count();
        bool changed = false;
        if (m == "nodepos") {
            const std::string text = gramsci::atomsToText(argc, argv);
            if (text == declared_nodes) return;   // an untouched field
            handle("nodes", argc, argv, false);
            declared_nodes = text;
            changed = true;
        } else if (m == "count") {
            setCount(static_cast<int>(atom_getfloat(&argv[0])), false);
            changed = count() != old;
        } else if (m == "select") {
            select(static_cast<int>(atom_getfloat(&argv[0])), false);
        } else if (m == "cursorx" || m == "cursory") {
            const float v = atom_getfloat(&argv[0]);
            moveCursor(m == "cursorx" ? v : cursor.x, m == "cursory" ? v : cursor.y, false);
            changed = true;
        } else {
            handle(m, argc, argv, false);
            changed = m == "normalize" || m == "curve";
        }
        if (changed) {
            pending_clear = std::max(pending_clear, old);
            clock_delay(output_clock, 0.0);
        }
    }

    static void loadbangMethod(GrNodes* self, t_floatarg action) {
        if (static_cast<int>(action) != 0) return;   // LB_LOAD
        gramsci::StateLock lk(self->stateMutex());
        self->onBang(0);
    }
};

extern "C" void setup_gr0x2enodes(void) {
    GrNodes::registerClass("gr.nodes");
    class_addmethod(GrNodes::pdClass(), reinterpret_cast<t_method>(&GrNodes::loadbangMethod),
                    gensym("loadbang"), A_DEFFLOAT, 0);
}
