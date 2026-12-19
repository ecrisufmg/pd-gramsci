/**
 * @file osc_monitor.cpp
 * @brief gr.osc.monitor - a view of the Open Sound Control messages that arrive at its inlet: many addresses at
 *        once, in time lanes, coordinate plots (xy, polar, 3D) and a console.
 *
 * [gr.osc.monitor]
 *
 * It does not listen to the network: connect outlet 1 of one or more [gr.osc.receive] (the full message
 * `address <addr> <types> <values...>`), the control outlet of [gr.osc.route], or send `/addr <values...>`.
 * The monitor keeps the catalog and a history of every address it gets. Each address has three boxes, under a column
 * icon each: plot (a lane in the time plot), coord (the coordinate panel) and console. The "none" button unticks all
 * boxes of all addresses; a click on a column icon unticks that column only. Each address also has its own style (line, scatter,
 * bars), persistence (keep, time, value), grouping of its numbers (pick, pairs, triples), list items and axis
 * indices. Selecting an address publishes it to the hub, so gr.osc.receive @follow 1 follows the click.
 *
 * Messages (<addr> is optional and defaults to the selected address):
 *   /addr <values...>, address <addr> <types> <values...>, view dash|list|plot|xy|polar|3d, sel <addr>, follow 0|1,
 *   show <addr> plot|coord|console 0|1, none [plot|coord|console], traces <addr> all|none|<i...>, axes <addr> <x> <y> [<z>],
 *   x|y|z <i>, group <addr> pick|pairs|triples|<N>, stride <addr> <N>, style <addr> line|scatter|bars, persist <addr> keep|time|value,
 *   decay <addr> <s>, decayitem <addr> <i|-1>, range <addr> <min> <max>|auto, dstyle, dpersist, ddecay (defaults), auto 0|1,
 *   coords xy|polar|3d, sph 0|1, rotate <yaw> <pitch>, sidebar|lanes|coordpanel|console 0|1,
 *   splits <side> <coord> <console>,
 *   span <s>, history <n>, freeze 0|1, clear, ttl <s>, min <v>, max <v>, xrange <a> <b>|auto, yrange <a> <b>|auto,
 *   azrange <a> <b>, elrange <a> <b>, rhomax <v>, items, state, dark 0|1, theme <name>.
 * Outlet 0 (control): state <view> <addr> <follow> <freeze>, item <addr> <types> <min> <max> <count>,
 *   items <n>, error <text>.
 */
#include "gramsci.hpp"
#include "gr_osc_hub.h"
#include "gr_keymon.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <sstream>
#include <limits>
#include <string>
#include <vector>

namespace oh = gramsci::oschub;
namespace osc = gramsci::osc;

class GrOscMonitor : public gramsci::Object<GrOscMonitor> {
public:
    using Base = gramsci::Object<GrOscMonitor>;
    using Base::hdr;
    using Base::repaint;
    using Base::stateMutex;
    using Base::width;
    using Base::height;
    using Base::useTheme;
    using PropertyBuilder = typename Base::PropertyBuilder;
    using StateWriter = typename Base::StateWriter;
    using Atoms = typename Base::Atoms;

    static constexpr const char* kObj = "gr.osc.monitor";
    static constexpr float kHeader = 17.0f;
    static constexpr float kChips = 24.0f;
    static constexpr float kChipH = 18.0f;
    static constexpr float kBodyTop = 41.0f;
    static constexpr float kFooter = 18.0f;
    static constexpr float kListRow = 14.0f;
    static constexpr float kListHead = 12.0f;
    static constexpr float kRow = 16.0f;          // address row of the sidebar
    static constexpr float kBox = 11.0f;          // checkbox
    static constexpr float kInspector = 104.0f;
    static constexpr float kPanelHead = 15.0f;
    static constexpr float kMinLane = 46.0f;
    static constexpr float kConsoleRow = 11.0f;
    static constexpr int kMaxItems = 1024;        // numbers kept per message
    static constexpr int kMaxAddresses = 128;     // addresses with history
    static constexpr int kConsoleCap = 500;
    static constexpr int kBudget = 1500;          // primitives drawn per address
    static constexpr int kItemChips = 16;         // item toggles per page

    static constexpr bool followsDefaultTheme() { return true; }
    static constexpr bool keepsByDefault() { return true; }

    enum View { Dash = 0, List, Lanes, XY, Polar, Space, kViews };
    enum Style { Line = 0, Scatter, Bars };
    enum Persist { Keep = 0, Time, Value };
    enum Group { Pick = 0, Pairs, Triples, Stride };

    struct Cfg {
        bool plot = false, coord = false, con = false;
        bool user = false;                        // touched by hand: no automatic boxes, saved with the patch
        int style = Line, persist = Keep, group = Pick, stride = 5;
        double decay = 2.0;
        int ditem = -1;                           // item whose value sets the lifetime (-1: the point itself)
        int x = 0, y = 1, z = 2;
        std::string traces = "all";               // "all", "none" or a list of indices
        bool fixed_range = false;
        double rmin = 0.0, rmax = 1.0;
        float hue = -1.0f;                        // < 0 = auto, 0..1 = custom hue
    };
    struct Sample {
        double t = 0.0;
        std::vector<float> v;                     // NaN where the argument is not a number
    };
    struct Hist {
        std::deque<Sample> s;
        float lo = 0.0f, hi = 0.0f, maxabs = 0.0f;
        std::vector<float> imax;                  // largest magnitude seen per item
        bool any = false;
        bool text = false;                        // had a non numeric argument
        size_t width = 0;                         // numbers in the last message
        int numbers = 0;
        mutable double lane_lo = -1.0, lane_hi = 1.0;
    };
    struct Row { double t; std::string address, text; };
    struct Box {
        float x = 0, y = 0, w = 0, h = 0;
        bool has(float px, float py) const { return w > 0 && px >= x && px < x + w && py >= y && py < y + h; }
    };
    struct Hit { Box box; int kind; int arg; std::string address; };
    enum HitKind { HBox, HRow, HFolder, HListScroll, HStyle, HPersist, HGroup, HGroupNum, HColor, HItem, HItemPage, HAxis, HDecay, HRange, HCoords, HSph, HXYLock, HXY01, HXYPM1, HXYZoom, HListUp,
                   HListDown, HLaneUp, HLaneDown, HConUp, HConDown, H3D,
                   HTogglePanel, HSplitSide, HSplitCoord, HSplitCon,
                   HNone };
    struct Pt { float x, y, z, a; };

    int view = Dash;
    std::string sel;
    bool follow = false, freeze = false;
    double span = 10.0, ttl = 0.0;
    int hist_cap = 1024;
    bool has_min = false, has_max = false;
    double fixed_min = 0.0, fixed_max = 0.0;
    bool has_xrange = false, has_yrange = false;
    double xy_xmin = 0.0, xy_xmax = 1.0, xy_ymin = 0.0, xy_ymax = 1.0;
    std::string xrange_text, yrange_text;
    mutable double last_xy_xlo = -1.0, last_xy_xhi = 1.0, last_xy_ylo = -1.0, last_xy_yhi = 1.0;
    double azmin = -180.0, azmax = 180.0, elmin = -90.0, elmax = 90.0, rhomax = 1.0;
    std::string azrange_text, elrange_text;      // the property field as typed (may hold an invalid pair)

    Cfg defaults;
    bool autoboxes = true;
    mutable std::string first_coord;             // the address that got the coordinate panel by itself
    std::map<std::string, Cfg> cfgs;
    std::map<std::string, Hist> hists;
    std::deque<Row> console;
    int coords = XY;                             // XY, Polar or Space
    bool sph = false;                            // 3D: read the values as azimuth, rho, elevation
    double yaw = 35.0, pitch = 25.0;
    bool show_sidebar = true, show_lanes = true, show_coords = true, show_console = true;
    float split_side = 0.25f, split_coord = 0.42f, split_console = 0.26f;

    uint64_t last_sel_version = 0, received = 0;
    double last_prune = 0.0, freeze_at = 0.0;

    std::map<std::string, oh::Entry> catalog;    // of the messages that came through the inlet
    std::map<std::string, double> last_time;
    std::vector<oh::Entry> entries;

    int scroll = 0, hover = -1, selected_row = -1, lane_scroll = 0, con_scroll = 0, item_page = 0;
    bool expanded = true;
    int expanded_h = 0;

    void setExpanded(bool exp) {
        if (expanded == exp) return;
        if (!exp) expanded_h = std::max(height(), 300);
        expanded = exp;
        setSize(width(), exp ? std::max(expanded_h, 300) : static_cast<int>(kHeader));
        repaint(gramsci::LAYER_ALL);
    }

    void onResized(int, int h) {
        if (expanded && h >= 100) expanded_h = h;
        repaint(gramsci::LAYER_ALL);
    }

    std::set<std::string> collapsed_dirs;
    Box list_scroll_box;
    int list_scroll_total = 0;
    std::string hint;
    double hint_time = -10.0;
    std::vector<Hit> hits;                       // rebuilt by draw()
    int drag_kind = -1, drag_arg = 0;
    bool drag_moved = false;
    float drag_acc = 0.0f;

    bool dark = true;
    gramsci::Color c_bg, c_header, c_well, c_border, c_text, c_dim, c_accent, c_btn, c_warn, c_led, c_grid;

    t_clock* poll_clock = nullptr;
    t_clock* gui_clock = nullptr;
    t_clock* key_clock = nullptr;
    bool typing_group = false;
    bool keymon_on = false;
    std::string group_buf;

    ~GrOscMonitor() {
        if (keymon_on) gr_keymon::stop();
        if (poll_clock) clock_free(poll_clock);
        if (gui_clock) clock_free(gui_clock);
        if (key_clock) clock_free(key_clock);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.surface;
        c_header = gramsci::Color::lerp(t.surface, t.well, 0.35f);
        c_well = t.well;
        c_border = t.border;
        c_text = t.text;
        c_dim = t.textDim;
        c_accent = t.accent;
        c_btn = t.raised;
        c_warn = t.rec;
        c_led = t.led;
        c_grid = t.grid;
    }

    void applyOwnPalette(bool isDark) {
        dark = isDark;
        if (const gramsci::theme::Theme* t = gramsci::theme::builtin(isDark ? "dark" : "light")) onTheme(*t);
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        if (p.getPositionalFloat(0, 0.0f) > 0.0f || p.hasFlag("port"))
            post("[%s] it does not listen: connect outlet 1 of a [gr.osc.receive %d] to its inlet", kObj,
                 static_cast<int>(p.getFloat("port", p.getPositionalFloat(0, 0.0f))));
        coords = choice(p.getString("coords", "xy"), {"xy", "polar", "3d"}, 0) + XY;
        view = choice(p.getString("view", "dash"), viewNames(), Dash);
        if (view >= XY) coords = view;
        sel = p.getString("sel", "");
        follow = p.getBool("follow", false);
        freeze = p.getBool("freeze", false);
        if (freeze) freeze_at = oh::nowSeconds();
        span = std::clamp(static_cast<double>(p.getFloat("span", 10.0f)), 0.5, 600.0);
        hist_cap = std::clamp(static_cast<int>(p.getFloat("history", 1024.0f)), 64, 8192);
        ttl = std::max(0.0, static_cast<double>(p.getFloat("ttl", 0.0f)));
        defaults.x = std::max(0, static_cast<int>(p.getFloat("x", 0.0f)));
        defaults.y = std::max(0, static_cast<int>(p.getFloat("y", 1.0f)));
        defaults.z = std::max(0, static_cast<int>(p.getFloat("z", 2.0f)));
        defaults.style = choice(p.getString("dstyle", "line"), {"line", "scatter", "bars"}, 0);
        defaults.persist = choice(p.getString("dpersist", "keep"), {"keep", "time", "value"}, 0);
        defaults.decay = std::clamp(static_cast<double>(p.getFloat("ddecay", 2.0f)), 0.05, 600.0);
        autoboxes = p.getBool("auto", true);
        sph = p.getBool("sph", false);
        show_sidebar = p.getBool("sidebar", true);
        show_lanes = p.getBool("lanes", true);
        show_coords = p.getBool("coordpanel", true);
        show_console = p.getBool("console", true);
        yaw = p.getFloat("yaw", 35.0f);
        pitch = std::clamp(static_cast<double>(p.getFloat("pitch", 25.0f)), -90.0, 90.0);
        fixed_min = p.getFloat("min", 0.0f);
        fixed_max = p.getFloat("max", 0.0f);
        has_min = p.hasFlag("min");
        has_max = p.hasFlag("max");
        azmin = p.getFloat("azmin", -180.0f);
        azmax = p.getFloat("azmax", 180.0f);
        elmin = p.getFloat("elmin", -90.0f);
        elmax = p.getFloat("elmax", 90.0f);
        rhomax = std::max(1e-6, static_cast<double>(p.getFloat("rhomax", 1.0f)));
        if (const auto v = p.getFloatList("xrange"); v.size() >= 2 && v[0] != v[1]) {
            xy_xmin = std::min(v[0], v[1]); xy_xmax = std::max(v[0], v[1]); has_xrange = true;
        }
        if (const auto v = p.getFloatList("yrange"); v.size() >= 2 && v[0] != v[1]) {
            xy_ymin = std::min(v[0], v[1]); xy_ymax = std::max(v[0], v[1]); has_yrange = true;
        }
        if (const auto v = p.getFloatList("azrange"); v.size() >= 2) { azmin = v[0]; azmax = v[1]; }
        if (const auto v = p.getFloatList("elrange"); v.size() >= 2) { elmin = v[0]; elmax = v[1]; }
        dark = p.getBool("dark", true) && !p.getBool("light", false);
        applyOwnPalette(dark);
        useTheme(p);

        createDspOutlets(0, 1);
        hdr.inlets = 1;
        expanded_h = std::max(height(), 300);
        setResizable(true, 460, static_cast<int>(kHeader), false);
        setSize(std::max(460.0f, p.getFloat("width w", 860.0f)), std::max(300.0f, p.getFloat("height h", 520.0f)));
        setGuiFps(20.0f);
        keepWithPatch(p);
        last_sel_version = oh::hub()->selectionVersion();
        poll_clock = clock_new(this, reinterpret_cast<t_method>(&GrOscMonitor::onPollTick));
        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrOscMonitor::onGuiTick));
        key_clock = clock_new(this, reinterpret_cast<t_method>(&GrOscMonitor::onKeyPoll));
        clock_delay(poll_clock, 30.0);
        clock_delay(gui_clock, 60.0);
    }

    static const std::vector<const char*>& viewNames() {
        static const std::vector<const char*> n = {"dash", "list", "plot", "xy", "polar", "3d"};
        return n;
    }
    static const char* viewName(int v) { return viewNames()[static_cast<size_t>(std::clamp(v, 0, kViews - 1))]; }
    static int choice(const std::string& s, const std::vector<const char*>& opts, int fallback) {
        for (size_t i = 0; i < opts.size(); ++i)
            if (s == opts[i]) return static_cast<int>(i);
        return fallback;
    }
    static const char* styleName(int v) { return v == Scatter ? "scatter" : v == Bars ? "bars" : "line"; }
    static const char* persistName(int v) { return v == Time ? "time" : v == Value ? "value" : "keep"; }
    static void applyGroupStride(Cfg& c, int n) {
        if (n <= 1) c.group = Pick;
        else if (n == 2) c.group = Pairs;
        else if (n == 3) c.group = Triples;
        else { c.group = Stride; c.stride = std::clamp(n, 2, kMaxItems); }
    }

    void stopGroupTyping(bool commit) {
        if (commit && !group_buf.empty() && !sel.empty()) {
            const int n = std::atoi(group_buf.c_str());
            applyGroupStride(touch(sel), n);
        }
        typing_group = false;
        group_buf.clear();
        if (keymon_on) {
            keymon_on = false;
            gr_keymon::stop();
            clock_unset(key_clock);
        }
    }

    static void onKeyPoll(GrOscMonitor* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->keymon_on) return;
        int code = 0;
        while (self->keymon_on && gr_keymon::pop(code)) {
            if (code == 13 || code == 10) {
                self->stopGroupTyping(true);
                self->repaint(gramsci::LAYER_ALL);
                return;
            }
            if (code == 27) {
                self->stopGroupTyping(false);
                self->repaint(gramsci::LAYER_ALL);
                return;
            }
            if (code == 8 || code == 127) {
                if (!self->group_buf.empty()) self->group_buf.pop_back();
            } else if (code >= '0' && code <= '9' && self->group_buf.size() < 4) {
                self->group_buf.push_back(static_cast<char>(code));
            }
            self->repaint(gramsci::LAYER_ALL);
        }
        if (self->keymon_on) clock_delay(self->key_clock, 15.0);
    }

    static const char* groupName(int v) { return v == Pairs ? "pairs" : v == Triples ? "triples" : v == Stride ? "stride" : "pick"; }

    double refTime() const { return freeze ? freeze_at : oh::nowSeconds(); }

    // ------------------------------------------------------------------ clocks
    static void onPollTick(GrOscMonitor* self) {
        gramsci::StateLock lk(self->stateMutex());
        const double now = oh::nowSeconds();
        if (self->ttl > 0.0 && now - self->last_prune > 1.0) {
            for (auto it = self->catalog.begin(); it != self->catalog.end();) {
                if (now - self->last_time[it->first] > self->ttl) it = self->catalog.erase(it);
                else ++it;
            }
            for (auto it = self->hists.begin(); it != self->hists.end();) {
                if (!it->second.s.empty() && now - it->second.s.back().t > self->ttl) it = self->hists.erase(it);
                else ++it;
            }
            self->last_prune = now;
        }
        self->refreshFollow();
        self->refreshCatalog();
        clock_delay(self->poll_clock, 30.0);
    }

    static void onGuiTick(GrOscMonitor* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->expanded) self->repaint(gramsci::LAYER_MAIN);
        clock_delay(self->gui_clock, 60.0);
    }

    void refreshFollow() {
        if (!follow) return;
        auto* hub = oh::hub();
        const uint64_t v = hub->selectionVersion();
        if (v == last_sel_version) return;
        last_sel_version = v;
        const std::string s = hub->selected();
        if (!s.empty() && s != sel) selectAddress(s, false);
    }

    void refreshCatalog() {
        entries.clear();
        for (const auto& kv : catalog) entries.push_back(kv.second);
        const int rows = view == List ? listRows() : sideRows();
        scroll = std::clamp(scroll, 0, std::max(0, static_cast<int>(entries.size()) - rows));
        selected_row = -1;
        for (int i = 0; i < static_cast<int>(entries.size()); ++i)
            if (entries[static_cast<size_t>(i)].address == sel) selected_row = i;
    }

    // ------------------------------------------------------------------ selection
    void selectAddress(const std::string& a, bool publish) {
        if (a.empty()) return;
        if (a != sel) {
            sel = a;
            item_page = 0;
        }
        refreshCatalog();
        if (publish) oh::hub()->setSelected(sel);
        if (oh::hub()->selectionVersion() != last_sel_version) last_sel_version = oh::hub()->selectionVersion();
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ data
    static bool numericType(osc::Type t) {
        return t == osc::Type::Int || t == osc::Type::Float || t == osc::Type::Double ||
               t == osc::Type::Int64 || t == osc::Type::Timetag || t == osc::Type::True || t == osc::Type::False;
    }
    static float numberOf(const oh::Arg& a) {
        if (a.type == osc::Type::True) return 1.0f;
        if (a.type == osc::Type::False) return 0.0f;
        return static_cast<float>(a.num);
    }

    // The boxes of an address nobody touched: numbers get a lane, text goes to the console, and only the first
    // address that looks like a coordinate (2 or 3 numbers) goes to the coordinate panel. Long lists start as bars.
    void autoBoxes(const std::string& a, Cfg& c, int numbers, bool text) const {
        if (c.user || !autoboxes) return;
        const bool shape = !text && (numbers == 2 || numbers == 3);
        if (shape && first_coord.empty()) first_coord = a;
        c.plot = numbers >= 1 && !text;
        c.coord = shape && a == first_coord;
        c.con = text || numbers == 0;
        c.style = numbers > 8 ? static_cast<int>(Bars) : defaults.style;
    }

    // the settings of an address, created with the defaults and the automatic boxes
    Cfg& cfgFor(const std::string& a) {
        auto it = cfgs.find(a);
        if (it != cfgs.end()) return it->second;
        Cfg c = defaults;
        auto h = hists.find(a);
        if (h != hists.end()) autoBoxes(a, c, h->second.numbers, h->second.text);
        else {
            for (const auto& e : entries) {
                if (e.address != a) continue;
                int n = 0;
                bool text = false;
                for (const auto& g : e.last) { if (numericType(g.type)) ++n; else text = true; }
                autoBoxes(a, c, n, text);
            }
        }
        return cfgs.emplace(a, c).first->second;
    }
    const Cfg peek(const std::string& a) { return cfgFor(a); }
    Cfg& touch(const std::string& a) {
        Cfg& c = cfgFor(a);
        c.user = true;
        return c;
    }

    // the catalog goes on while frozen; the history does not
    void count(const oh::Message& m) {
        const double now = oh::nowSeconds();
        oh::Entry& e = catalog[m.address];
        double& last = last_time[m.address];
        if (e.address.empty()) {
            e.address = m.address;
            e.rate = 0.0;
        } else {                        // messages come in bursts: smooth the period, not 1/dt
            const double dt = std::max(0.0, now - last);
            const double period = (e.count == 1 || e.rate <= 0.0) ? std::max(0.005, dt) : 0.95 / e.rate + 0.05 * dt;
            e.rate = 1.0 / std::max(1e-4, period);
        }
        last = now;
        ++e.count;
        e.types = osc::typeTags(m);
        e.last = m.args;
        if (e.mn.size() < m.args.size()) {
            e.mn.resize(m.args.size(), std::numeric_limits<double>::infinity());
            e.mx.resize(m.args.size(), -std::numeric_limits<double>::infinity());
        }
        for (size_t i = 0; i < m.args.size(); ++i) {
            if (!numericType(m.args[i].type)) continue;
            const double v = numberOf(m.args[i]);
            if (!std::isfinite(v)) continue;
            e.mn[i] = std::min(e.mn[i], v);
            e.mx[i] = std::max(e.mx[i], v);
        }
    }

    void receiveMessage(const oh::Message& m) {
        if (m.address.empty() || m.address[0] != '/') return;
        ++received;
        const bool fresh = catalog.find(m.address) == catalog.end();
        count(m);
        record(m);
        if (fresh) refreshCatalog();
    }

    void record(const oh::Message& m) {
        if (freeze || m.address.empty()) return;
        if (hists.find(m.address) == hists.end() && static_cast<int>(hists.size()) >= kMaxAddresses) return;
        Hist& h = hists[m.address];
        Sample s;
        s.t = oh::nowSeconds();
        const size_t n = std::min<size_t>(m.args.size(), kMaxItems);
        s.v.assign(n, std::numeric_limits<float>::quiet_NaN());
        h.numbers = 0;
        bool text = false;
        for (size_t i = 0; i < n; ++i) {
            if (!numericType(m.args[i].type)) { text = true; continue; }
            const float v = numberOf(m.args[i]);
            if (!std::isfinite(v)) continue;
            s.v[i] = v;
            ++h.numbers;
            if (!h.any) { h.lo = h.hi = v; h.any = true; }
            h.lo = std::min(h.lo, v);
            h.hi = std::max(h.hi, v);
            h.maxabs = std::max(h.maxabs, std::fabs(v));
            if (h.imax.size() <= i) h.imax.resize(i + 1, 0.0f);
            h.imax[i] = std::max(h.imax[i], std::fabs(v));
        }
        h.text = h.text || text;
        h.width = n;
        Cfg& c = cfgFor(m.address);
        autoBoxes(m.address, c, h.numbers, h.text);
        if (c.con) {
            console.push_back({s.t, m.address, oh::summary(m.args)});
            while (static_cast<int>(console.size()) > kConsoleCap) console.pop_front();
            if (con_scroll > 0) con_scroll = std::min(con_scroll + 1, kConsoleCap - 1);
        }
        h.s.push_back(std::move(s));
        while (static_cast<int>(h.s.size()) > hist_cap) h.s.pop_front();
    }

    const Hist* histOf(const std::string& a) const {
        auto it = hists.find(a);
        return it == hists.end() ? nullptr : &it->second;
    }

    static std::vector<char> traceMask(const std::string& spec, size_t n) {
        std::vector<char> m(n, spec == "all" ? 1 : 0);
        if (spec == "all" || spec == "none") return m;
        std::istringstream in(spec);
        float v = 0.0f;
        while (in >> v)
            if (v >= 0.0f && static_cast<size_t>(v) < n) m[static_cast<size_t>(v)] = 1;
        return m;
    }
    static std::string maskText(const std::vector<char>& m) {
        size_t on = 0;
        for (char c : m) on += c ? 1 : 0;
        if (on == m.size()) return "all";
        if (on == 0) return "none";
        std::string out;
        for (size_t i = 0; i < m.size(); ++i)
            if (m[i]) out += (out.empty() ? "" : " ") + std::to_string(i);
        return out;
    }

    static float itemMax(const Hist& h, size_t i) { return i < h.imax.size() ? h.imax[i] : h.maxabs; }

    // opacity of a point: 0 = gone
    float alphaOf(const Cfg& c, const Hist& h, const Sample& s, double now, float own, float ownmax) const {
        if (c.persist == Keep) return 1.0f;
        const double age = std::max(0.0, now - s.t);
        double life = c.decay;
        if (c.persist == Value) {
            float v = own, mx = ownmax;
            if (c.ditem >= 0) {
                v = static_cast<size_t>(c.ditem) < s.v.size() ? s.v[static_cast<size_t>(c.ditem)] : 0.0f;
                mx = itemMax(h, c.ditem);
            }
            if (!std::isfinite(v)) v = 0.0f;
            life = c.decay * std::clamp(std::fabs(v) / std::max(1e-9f, mx), 0.0f, 1.0f);
        }
        if (life <= 0.0 || age >= life) return 0.0f;
        return static_cast<float>(std::clamp(1.0 - age / life, 0.08, 1.0));
    }

    gramsci::Color colorOf(const std::string& a, int item = 0) const {
        auto it = cfgs.find(a);
        float base_hue = (it != cfgs.end()) ? it->second.hue : -1.0f;
        if (base_hue < 0.0f) {
            int k = 0;
            for (size_t i = 0; i < entries.size(); ++i)
                if (entries[i].address == a) k = static_cast<int>(i);
            base_hue = std::fmod(0.56f + k * 0.381966f, 1.0f);
        }
        const float hue = std::fmod(base_hue + item * 0.085f, 1.0f);
        return gramsci::Color::fromHSB(hue, item % 2 ? 0.50f : 0.72f, dark ? 0.96f : 0.58f);
    }

    int firstNumericIndex(const oh::Entry& e) const {
        for (size_t i = 0; i < e.types.size(); ++i) {
            const char c = e.types[i];
            if (c == 'i' || c == 'f' || c == 'd' || c == 'h' || c == 't') return static_cast<int>(i);
        }
        return -1;
    }
    static int numericCount(const oh::Entry& e) {
        int n = 0;
        for (const auto& a : e.last) if (numericType(a.type)) ++n;
        return n;
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { emitState(); }
    void onFloat(int, float) {}

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel_name = s ? s->s_name : "";
        if (!sel_name.empty() && sel_name[0] == '/') {                    // /addr values...
            oh::Message m;
            m.address = sel_name;
            for (int k = 0; k < argc; ++k) {
                osc::Arg a;
                if (argv[k].a_type == A_SYMBOL) {
                    a.type = osc::Type::String;
                    a.text = argv[k].a_w.w_symbol->s_name;
                } else {
                    a.type = osc::Type::Float;
                    a.num = atom_getfloat(&argv[k]);
                }
                m.args.push_back(std::move(a));
            }
            receiveMessage(m);
            return;
        }
        if (sel_name == "address" && argc >= 1) {
            // from [gr.osc.receive]: address <addr> ...; from [gr.osc.route]: address <slot> <addr> ...
            if (argv[0].a_type == A_FLOAT) { --argc; ++argv; }
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol->s_name[0] == '/') {
                receiveMessage(oh::messageFromAtoms(argc, argv));
                return;
            }
        }
        // the other control messages of the outlet of [gr.osc.receive]
        if (sel_name == "item" || sel_name == "sent" || sel_name == "error" || sel_name == "count" ||
            ((sel_name == "items" || sel_name == "state") && argc > 0)) return;
        if (sel_name == "items") { emitItems(); return; }
        if (!setParam(sel_name, argc, argv)) pd_error(&hdr.pd, "[%s] unknown message: %s", kObj, sel_name.c_str());
    }

    static bool pairFrom(int argc, t_atom* argv, double& a, double& b) {
        if (argc >= 2 && argv[0].a_type == A_FLOAT && argv[1].a_type == A_FLOAT) {
            a = atom_getfloat(&argv[0]);
            b = atom_getfloat(&argv[1]);
            return true;
        }
        const std::string text = gramsci::atomsToText(argc, argv);
        char* end = nullptr;
        const double x = std::strtod(text.c_str(), &end);
        if (!end || end == text.c_str()) return false;
        const double y = std::strtod(end, &end);
        if (end == text.c_str()) return false;
        a = x;
        b = y;
        return true;
    }

    void setView(int v) {
        view = std::clamp(v, 0, kViews - 1);
        if (view >= XY) coords = view;
        scroll = 0;
        refreshCatalog();
    }
    void setCoords(int v) {
        coords = std::clamp(v, static_cast<int>(XY), static_cast<int>(Space));
        if (view >= XY) view = coords;
    }

    // "[<addr>] values...": the address defaults to the selected one
    static std::string takeAddress(int& argc, t_atom*& argv, const std::string& fallback) {
        if (argc > 0 && argv[0].a_type == A_SYMBOL) {
            const std::string a = atom_getsymbol(&argv[0])->s_name;
            if (!a.empty() && (a[0] == '/' || a == "sel")) {
                --argc;
                ++argv;
                return a == "sel" ? fallback : a;
            }
        }
        return fallback;
    }

    static int choiceArg(int argc, t_atom* argv, const std::vector<const char*>& opts, int fallback) {
        if (argc < 1) return fallback;
        if (argv[0].a_type == A_FLOAT) return std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, static_cast<int>(opts.size()) - 1);
        return choice(atom_getsymbol(&argv[0])->s_name, opts, fallback);
    }

    bool addressMessage(const std::string& name, int argc, t_atom* argv) {
        static const char* const names[] = {"show", "traces", "axes", "x", "y", "z", "group", "stride", "style", "persist",
                                            "decay", "decayitem", "range", "color"};
        bool known = false;
        for (const char* n : names) known = known || name == n;
        if (!known) return false;
        const std::string a = takeAddress(argc, argv, sel);
        auto intAt = [&](int i, int d) {
            return (argc > i && argv[i].a_type == A_FLOAT) ? static_cast<int>(atom_getfloat(&argv[i])) : d;
        };
        // with nothing selected the message sets the default of the addresses to come
        Cfg& c = a.empty() ? defaults : touch(a);
        if (name == "show") {
            if (argc < 1 || argv[0].a_type != A_SYMBOL) return true;
            const std::string what = atom_getsymbol(&argv[0])->s_name;
            const bool on = intAt(1, 1) != 0;
            if (what == "plot") c.plot = on;
            else if (what == "coord" || what == "coords") c.coord = on;
            else if (what == "console") c.con = on;
            else pd_error(&hdr.pd, "[%s] show: plot, coord or console", kObj);
        } else if (name == "traces") {
            std::string t = gramsci::atomsToText(argc, argv);
            c.traces = t.empty() ? "all" : t;
        } else if (name == "axes") {
            c.x = std::max(0, intAt(0, c.x));
            c.y = std::max(0, intAt(1, c.y));
            c.z = std::max(0, intAt(2, c.z));
        } else if (name == "x" || name == "y" || name == "z") {
            int& t = name == "x" ? c.x : name == "y" ? c.y : c.z;
            t = std::max(0, intAt(0, t));
            int& d = name == "x" ? defaults.x : name == "y" ? defaults.y : defaults.z;
            d = t;
        } else if (name == "group") {
            if (argc > 0 && argv[0].a_type == A_FLOAT) {
                applyGroupStride(c, static_cast<int>(atom_getfloat(&argv[0])));
            } else if (argc > 0 && argv[0].a_type == A_SYMBOL) {
                const std::string s = atom_getsymbol(&argv[0])->s_name;
                if (s == "pick") c.group = Pick;
                else if (s == "pair" || s == "pairs") c.group = Pairs;
                else if (s == "triple" || s == "triples") c.group = Triples;
                else if (s == "stride") c.group = Stride;
            }
        } else if (name == "stride") {
            if (argc > 0 && argv[0].a_type == A_FLOAT) applyGroupStride(c, static_cast<int>(atom_getfloat(&argv[0])));
        }
        else if (name == "style") c.style = choiceArg(argc, argv, {"line", "scatter", "bars"}, c.style);
        else if (name == "persist") c.persist = choiceArg(argc, argv, {"keep", "time", "value"}, c.persist);
        else if (name == "decay") {
            if (argc > 0) c.decay = std::clamp(static_cast<double>(atom_getfloat(&argv[0])), 0.05, 600.0);
        } else if (name == "decayitem") c.ditem = std::max(-1, intAt(0, c.ditem));
        else if (name == "range") {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL) {
                const std::string s = atom_getsymbol(&argv[0])->s_name;
                if (s == "auto" || s == "off") c.fixed_range = false;
            } else if (argc >= 2 && argv[0].a_type == A_FLOAT && argv[1].a_type == A_FLOAT) {
                const double a0 = atom_getfloat(&argv[0]), a1 = atom_getfloat(&argv[1]);
                c.rmin = std::min(a0, a1);
                c.rmax = std::max(a0, a1);
                c.fixed_range = (c.rmin < c.rmax);
            }
        } else if (name == "color") {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && std::string(atom_getsymbol(&argv[0])->s_name) == "auto") {
                c.hue = -1.0f;
            } else if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                float h = atom_getfloat(&argv[0]);
                if (h < 0.0f) c.hue = -1.0f;
                else {
                    if (h > 1.0f) h = std::fmod(h, 360.0f) / 360.0f;
                    c.hue = std::clamp(h, 0.0f, 1.0f);
                }
            }
        }
        return true;
    }

    // unticks one column of boxes (0 plot, 1 coord, 2 console; -1 all three) of every address known so far
    void untickBoxes(int column) {
        std::vector<std::string> all;
        for (const auto& kv : catalog) all.push_back(kv.first);
        for (const auto& kv : cfgs) all.push_back(kv.first);
        for (const auto& a : all) {
            Cfg& c = touch(a);
            if (column < 0 || column == 0) c.plot = false;
            if (column < 0 || column == 1) c.coord = false;
            if (column < 0 || column == 2) c.con = false;
        }
    }

    bool setParam(const std::string& name, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        auto flag = [&](bool d) { return num(d ? 1.0f : 0.0f) != 0.0f; };
        if (addressMessage(name, argc, argv)) {
        } else if (name == "port") {
            if (!restoringState())
                pd_error(&hdr.pd, "[%s] it does not listen: connect outlet 1 of [gr.osc.receive] to its inlet", kObj);
        } else if (name == "none") {
            int column = -1;
            if (argc > 0 && argv[0].a_type == A_SYMBOL) {
                column = choice(atom_getsymbol(&argv[0])->s_name, {"plot", "coord", "console"}, -2);
                if (column == -2) {
                    pd_error(&hdr.pd, "[%s] none: plot, coord or console", kObj);
                    return true;
                }
            }
            untickBoxes(column);
        } else if (name == "view") setView(choiceArg(argc, argv, viewNames(), view));
        else if (name == "coords") setCoords(choiceArg(argc, argv, {"xy", "polar", "3d"}, coords - XY) + XY);
        else if (name == "sel") {
            if (argc > 0) selectAddress(gramsci::atomsToText(argc, argv), true);
        } else if (name == "follow") {
            follow = flag(follow);
            last_sel_version = oh::hub()->selectionVersion() - 1;
        } else if (name == "dstyle") defaults.style = choiceArg(argc, argv, {"line", "scatter", "bars"}, defaults.style);
        else if (name == "dpersist") defaults.persist = choiceArg(argc, argv, {"keep", "time", "value"}, defaults.persist);
        else if (name == "ddecay") defaults.decay = std::clamp(static_cast<double>(num(static_cast<float>(defaults.decay))), 0.05, 600.0);
        else if (name == "auto") autoboxes = flag(autoboxes);
        else if (name == "sph") sph = flag(sph);
        else if (name == "sidebar") show_sidebar = flag(show_sidebar);
        else if (name == "lanes") show_lanes = flag(show_lanes);
        else if (name == "coordpanel") show_coords = flag(show_coords);
        else if (name == "console") show_console = flag(show_console);
        else if (name == "splits") {
            if (argc >= 1 && argv[0].a_type == A_FLOAT) split_side = std::clamp(atom_getfloat(&argv[0]), 0.10f, 0.70f);
            if (argc >= 2 && argv[1].a_type == A_FLOAT) split_coord = std::clamp(atom_getfloat(&argv[1]), 0.15f, 0.85f);
            if (argc >= 3 && argv[2].a_type == A_FLOAT) split_console = std::clamp(atom_getfloat(&argv[2]), 0.10f, 0.85f);
        }
        else if (name == "rotate") {
            yaw = num(static_cast<float>(yaw));
            if (argc > 1) pitch = std::clamp(static_cast<double>(atom_getfloat(&argv[1])), -90.0, 90.0);
        } else if (name == "yaw") yaw = num(static_cast<float>(yaw));
        else if (name == "pitch") pitch = std::clamp(static_cast<double>(num(static_cast<float>(pitch))), -90.0, 90.0);
        else if (name == "span") span = std::clamp(static_cast<double>(num(static_cast<float>(span))), 0.5, 600.0);
        else if (name == "history") {
            hist_cap = std::clamp(static_cast<int>(num(static_cast<float>(hist_cap))), 64, 8192);
            for (auto& kv : hists)
                while (static_cast<int>(kv.second.s.size()) > hist_cap) kv.second.s.pop_front();
        } else if (name == "freeze") setFreeze(flag(freeze));
        else if (name == "ttl") ttl = std::max(0.0, static_cast<double>(num(static_cast<float>(ttl))));
        else if (name == "min") { fixed_min = num(static_cast<float>(fixed_min)); has_min = true; }
        else if (name == "max") { fixed_max = num(static_cast<float>(fixed_max)); has_max = true; }
        else if (name == "xrange" || name == "yrange") {
            const bool is_x = (name == "xrange");
            bool& has_r = is_x ? has_xrange : has_yrange;
            double& r0 = is_x ? xy_xmin : xy_ymin;
            double& r1 = is_x ? xy_xmax : xy_ymax;
            std::string& txt = is_x ? xrange_text : yrange_text;
            double a = r0, b = r1;
            if (argc >= 1 && argv[0].a_type == A_SYMBOL) {
                const std::string s = atom_getsymbol(&argv[0])->s_name;
                if (s == "auto" || s == "off") { has_r = false; txt = "auto"; }
            } else if (pairFrom(argc, argv, a, b) && a != b) {
                r0 = std::min(a, b);
                r1 = std::max(a, b);
                has_r = true;
                char buf[48];
                std::snprintf(buf, sizeof buf, "%.3g %.3g", r0, r1);
                txt = buf;
            } else {
                txt = gramsci::atomsToText(argc, argv);
                if (txt.empty() || txt == "auto" || txt == "off") has_r = false;
            }
        }
        else if (name == "azrange") {
            double a = azmin, b = azmax;
            if (pairFrom(argc, argv, a, b)) {
                azmin = std::min(a, b);
                azmax = std::max(a, b);
                char buf[48];
                std::snprintf(buf, sizeof buf, "%.1f %.1f", azmin, azmax);
                azrange_text = buf;
            } else {
                azrange_text = gramsci::atomsToText(argc, argv);
            }
        } else if (name == "elrange") {
            double a = elmin, b = elmax;
            if (pairFrom(argc, argv, a, b)) {
                elmin = std::min(a, b);
                elmax = std::max(a, b);
                char buf[48];
                std::snprintf(buf, sizeof buf, "%.1f %.1f", elmin, elmax);
                elrange_text = buf;
            } else {
                elrange_text = gramsci::atomsToText(argc, argv);
            }
        } else if (name == "rhomax") rhomax = std::max(1e-6, static_cast<double>(num(1.0f)));
        else if (name == "cfg") restoreCfg(argc, argv);
        else if (name == "clear") clearAll();
        else if (name == "state") { emitState(); return true; }
        else if (name == "dark") { applyOwnPalette(num(1.0f) != 0.0f); clearThemeName(); }
        else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    void setFreeze(bool on) {
        if (on && !freeze) freeze_at = oh::nowSeconds();
        freeze = on;
    }

    void clearAll() {
        catalog.clear();
        last_time.clear();
        received = 0;
        entries.clear();
        hists.clear();
        console.clear();
        first_coord.clear();
        for (auto it = cfgs.begin(); it != cfgs.end();) {
            if (it->second.user) ++it;
            else it = cfgs.erase(it);
        }
        scroll = lane_scroll = con_scroll = 0;
        selected_row = -1;
    }

    // ------------------------------------------------------------------ output
    void emitState() {
        t_atom a[4];
        SETSYMBOL(&a[0], gensym(viewName(view)));
        SETSYMBOL(&a[1], gensym(sel.c_str()));
        SETFLOAT(&a[2], follow ? 1.0f : 0.0f);
        SETFLOAT(&a[3], freeze ? 1.0f : 0.0f);
        outletAnything(0, gensym("state"), 4, a);
        t_atom b;
        SETFLOAT(&b, static_cast<float>(entries.size()));
        outletAnything(0, gensym("items"), 1, &b);
    }

    void emitItems() {
        refreshCatalog();
        t_atom n;
        SETFLOAT(&n, static_cast<float>(entries.size()));
        outletAnything(0, gensym("items"), 1, &n);
        for (const auto& e : entries) {
            double lo = 0.0, hi = 0.0;
            const int k = firstNumericIndex(e);
            if (k >= 0) {
                if (k < static_cast<int>(e.mn.size()) && std::isfinite(e.mn[static_cast<size_t>(k)])) lo = e.mn[static_cast<size_t>(k)];
                if (k < static_cast<int>(e.mx.size()) && std::isfinite(e.mx[static_cast<size_t>(k)])) hi = e.mx[static_cast<size_t>(k)];
            }
            t_atom a[5];
            SETSYMBOL(&a[0], gensym(e.address.c_str()));
            SETSYMBOL(&a[1], gensym(e.types.c_str()));
            SETFLOAT(&a[2], static_cast<float>(lo));
            SETFLOAT(&a[3], static_cast<float>(hi));
            SETFLOAT(&a[4], static_cast<float>(e.count));
            outletAnything(0, gensym("item"), 5, a);
        }
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("Panels");
        b.addCombo("View", "view", view, viewNames());
        b.addCombo("Coordinates", "coords", coords - XY, {"xy", "polar", "3d"});
        b.addBool("Address sidebar", "sidebar", show_sidebar);
        b.addBool("Time lanes (dash)", "lanes", show_lanes);
        b.addBool("Coordinate panel (dash)", "coordpanel", show_coords);
        b.addBool("Console (dash)", "console", show_console);
        b.addBool("Automatic boxes", "auto", autoboxes);
        b.section("New addresses");
        b.addCombo("Style", "dstyle", defaults.style, {"line", "scatter", "bars"});
        b.addCombo("Persistence", "dpersist", defaults.persist, {"keep", "time", "value"});
        b.addFloat("Decay (s)", "ddecay", static_cast<float>(defaults.decay), 0.05f, 600.0f);
        b.addInt("X argument", "x", defaults.x, 0, 255);
        b.addInt("Y argument", "y", defaults.y, 0, 255);
        b.addInt("Z argument", "z", defaults.z, 0, 255);
        b.section("History");
        b.addFloat("Time span (s)", "span", static_cast<float>(span), 0.5f, 600.0f);
        b.addInt("Messages per address", "history", hist_cap, 64, 8192);
        b.addBool("Freeze", "freeze", freeze);
        b.addFloat("Drop after (s, 0 = never)", "ttl", static_cast<float>(ttl), 0.0f, 3600.0f);
        b.section("Ranges");
        b.addFloat("Minimum (0 = auto)", "min", static_cast<float>(fixed_min), -1e6f, 1e6f);
        b.addFloat("Maximum (0 = auto)", "max", static_cast<float>(fixed_max), -1e6f, 1e6f);
        {
            char buf[48];
            if (has_xrange) std::snprintf(buf, sizeof buf, "%.3g %.3g", xy_xmin, xy_xmax);
            b.addText("XY X range (min max | auto)", "xrange", has_xrange ? buf : (xrange_text.empty() ? "auto" : xrange_text.c_str()));
            if (has_yrange) std::snprintf(buf, sizeof buf, "%.3g %.3g", xy_ymin, xy_ymax);
            b.addText("XY Y range (min max | auto)", "yrange", has_yrange ? buf : (yrange_text.empty() ? "auto" : yrange_text.c_str()));
            std::snprintf(buf, sizeof buf, "%.1f %.1f", azmin, azmax);
            b.addText("Azimuth range", "azrange", azrange_text.empty() ? buf : azrange_text.c_str());
            std::snprintf(buf, sizeof buf, "%.1f %.1f", elmin, elmax);
            b.addText("Elevation range", "elrange", elrange_text.empty() ? buf : elrange_text.c_str());
        }
        b.addFloat("Rho maximum", "rhomax", static_cast<float>(rhomax), 1e-6f, 1e6f);
        b.addBool("3D: values are az rho el", "sph", sph);
        b.addFloat("3D yaw (deg)", "yaw", static_cast<float>(yaw), -360.0f, 360.0f);
        b.addFloat("3D pitch (deg)", "pitch", static_cast<float>(pitch), -90.0f, 90.0f);
        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string m = method;
        // the axis fields only set the defaults (the selected address has its own, in the inspector)
        if (m == "x" || m == "y" || m == "z") {
            int& d = m == "x" ? defaults.x : m == "y" ? defaults.y : defaults.z;
            if (argc > 0) d = std::max(0, static_cast<int>(atom_getfloat(argv)));
            return;
        }
        setParam(method, argc, argv);
    }

    // cfg <addr> <plot> <coord> <console> <style> <persist> <group> <decay> <decayitem> <x> <y> <z> <traces...>
    void saveCfgs(StateWriter& w) {
        for (const auto& kv : cfgs) {
            const Cfg& c = kv.second;
            if (!c.user) continue;
            Atoms a;
            a.s(kv.first).f(c.plot).f(c.coord).f(c.con).f(static_cast<float>(c.style)).f(static_cast<float>(c.persist))
             .f(static_cast<float>(c.group)).f(static_cast<float>(c.decay)).f(static_cast<float>(c.ditem))
             .f(static_cast<float>(c.x)).f(static_cast<float>(c.y)).f(static_cast<float>(c.z)).words(c.traces);
            w.msg("cfg", a);
            if (c.group == Stride)
                w.msg("stride", Atoms().s(kv.first).f(static_cast<float>(c.stride)));
            if (c.fixed_range && c.rmin < c.rmax)
                w.msg("range", Atoms().s(kv.first).f(static_cast<float>(c.rmin)).f(static_cast<float>(c.rmax)));
            if (c.hue >= 0.0f)
                w.msg("color", Atoms().s(kv.first).f(c.hue));
        }
    }
    void restoreCfg(int argc, t_atom* argv) {
        if (argc < 13 || argv[0].a_type != A_SYMBOL) return;
        const std::string a = atom_getsymbol(&argv[0])->s_name;
        auto f = [&](int i) { return atom_getfloat(&argv[i]); };
        Cfg& c = touch(a);
        c.plot = f(1) != 0.0f;
        c.coord = f(2) != 0.0f;
        c.con = f(3) != 0.0f;
        c.style = std::clamp(static_cast<int>(f(4)), 0, 2);
        c.persist = std::clamp(static_cast<int>(f(5)), 0, 2);
        c.group = std::clamp(static_cast<int>(f(6)), 0, 3);
        c.decay = std::clamp(static_cast<double>(f(7)), 0.05, 600.0);
        c.ditem = static_cast<int>(f(8));
        c.x = static_cast<int>(f(9));
        c.y = static_cast<int>(f(10));
        c.z = static_cast<int>(f(11));
        c.traces = gramsci::atomsToText(argc - 12, argv + 12);
    }

    void saveState(StateWriter& w) {
        if (!sel.empty()) w.msg("sel", Atoms().s(sel));
        w.msg("sidebar", {show_sidebar ? 1.0f : 0.0f});
        w.msg("lanes", {show_lanes ? 1.0f : 0.0f});
        w.msg("coordpanel", {show_coords ? 1.0f : 0.0f});
        w.msg("console", {show_console ? 1.0f : 0.0f});
        w.msg("splits", {split_side, split_coord, split_console});
        if (has_xrange) w.msg("xrange", Atoms().f(static_cast<float>(xy_xmin)).f(static_cast<float>(xy_xmax)));
        if (has_yrange) w.msg("yrange", Atoms().f(static_cast<float>(xy_ymin)).f(static_cast<float>(xy_ymax)));
        saveCfgs(w);
    }
    void restoreState(const char* selector, int argc, t_atom* argv) {
        setParam(selector ? selector : "", argc, argv);
    }

    void savePreset(StateWriter& w) {
        w.msg("coords", Atoms().s(viewName(coords)));
        w.msg("view", Atoms().s(viewName(view)));
        w.msg("follow", {follow ? 1.0f : 0.0f});
        w.msg("span", {static_cast<float>(span)});
        w.msg("history", {static_cast<float>(hist_cap)});
        w.msg("freeze", {freeze ? 1.0f : 0.0f});
        if (has_min) w.msg("min", {static_cast<float>(fixed_min)});
        if (has_max) w.msg("max", {static_cast<float>(fixed_max)});
        w.msg("azrange", Atoms().f(static_cast<float>(azmin)).f(static_cast<float>(azmax)));
        w.msg("elrange", Atoms().f(static_cast<float>(elmin)).f(static_cast<float>(elmax)));
        w.msg("rhomax", {static_cast<float>(rhomax)});
        w.msg("ttl", {static_cast<float>(ttl)});
        w.msg("sph", {sph ? 1.0f : 0.0f});
        w.msg("rotate", {static_cast<float>(yaw), static_cast<float>(pitch)});
        saveState(w);
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s ? s : "", argc, argv); }
    void presetOutput() { emitState(); }

    // ------------------------------------------------------------------ layout
    float chipWidth() const { return (static_cast<float>(width()) - 16.0f - (kViews - 1) * 4.0f) / kViews; }
    float chipX(int i) const { return 8.0f + i * (chipWidth() + 4.0f); }
    int chipAt(float x, float y) const {
        if (y < kChips || y >= kChips + kChipH) return -1;
        for (int i = 0; i < kViews; ++i)
            if (x >= chipX(i) && x < chipX(i) + chipWidth()) return i;
        return -1;
    }
    bool freezeHit(float x, float y) const {
        const float W = static_cast<float>(width());
        return y >= 2.0f && y < kHeader - 1.0f && x >= W - 138.0f && x < W - 82.0f;
    }
    bool clearHit(float x, float y) const {
        const float W = static_cast<float>(width());
        return y >= 2.0f && y < kHeader - 1.0f && x >= W - 78.0f && x < W - 24.0f;
    }
    int listRows() const {
        return std::max(1, static_cast<int>((static_cast<float>(height()) - kFooter - kBodyTop - kListHead) / kListRow));
    }
    float bodyHeight() const { return static_cast<float>(height()) - kBodyTop - kFooter; }
    float sideWidth() const {
        if (!show_sidebar) return 0.0f;
        const float W = static_cast<float>(width());
        return std::clamp(W * split_side, 120.0f, std::max(120.0f, W - 120.0f));
    }
    float inspectorHeight() const { return bodyHeight() >= 200.0f ? kInspector : 0.0f; }
    int sideRows() const {
        return std::max(1, static_cast<int>((bodyHeight() - kPanelHead - inspectorHeight()) / kRow));
    }

    // ------------------------------------------------------------------ drawing
    void hit(const Box& b, int kind, int arg = 0, const std::string& a = std::string()) { hits.push_back({b, kind, arg, a}); }

    void label(gramsci::Graphics& g, const std::string& t, float x, float cy, float w, float fs, const gramsci::Color& c) {
        if (w < 4.0f) return;
        std::string s = t;
        if (this->textWidth(s, fs) > w) {
            while (!s.empty() && this->textWidth(s + "..", fs) > w) s.pop_back();
            s += "..";
        }
        g.setColor(c);
        this->drawTextCY(g, s, x, cy, w + 4.0f, fs);
    }

    void chip(gramsci::Graphics& g, const Box& b, const std::string& t, bool on, bool enabled = true) {
        g.setColor(on ? c_accent : (enabled ? c_btn : c_bg));
        g.fillRoundedRect(b.x, b.y, b.w, b.h, 3.0f);
        const float tw = this->textWidth(t, 7.0f);
        label(g, t, b.x + std::max(2.0f, (b.w - tw) * 0.5f), b.y + b.h * 0.5f, b.w - 3.0f, 7.0f,
              on ? c_bg : (enabled ? c_text : c_dim));
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        hits.clear();
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, kHeader - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, kHeader, W - 1.0f, kHeader, 1.0f);
        }
        const float cy_h = kHeader * 0.5f;
        this->drawObjectName(g, kObj, 8.0f, cy_h, 8.5f, c_text, c_header);
        char buf[64];
        std::snprintf(buf, sizeof buf, "%zu addr", entries.size());
        label(g, buf, 112.0f, cy_h, 60.0f, 8.0f, c_dim);
        std::snprintf(buf, sizeof buf, "%llu msg", static_cast<unsigned long long>(received));
        label(g, buf, 178.0f, cy_h, 90.0f, 8.0f, c_dim);
        g.setColor(c_text.withAlpha(0.75f));
        const float cd = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy_h + cd, W - 11.0f, cy_h - cd, 1.4f);
        g.drawLine(W - 11.0f, cy_h - cd, W - 8.0f, cy_h + cd, 1.4f);
        if (!expanded) return;
        chip(g, {W - 138.0f, 2.0f, 56.0f, kHeader - 4.0f}, "FREEZE", freeze);
        chip(g, {W - 78.0f, 2.0f, 52.0f, kHeader - 4.0f}, "CLEAR", false);
        if (view != List && W >= 420.0f) {
            const bool dash = (view == Dash);
            const int nchips = dash ? 4 : 1;
            const char* const pnames[4] = {"addr", "plot", "xy", "con"};
            const bool pon[4] = {show_sidebar, show_lanes, show_coords, show_console};
            const float pw = 32.0f, pg = 3.0f;
            const float px0 = W - 144.0f - nchips * (pw + pg);
            if (px0 >= 245.0f || (!dash && px0 >= 245.0f)) {
                for (int i = 0; i < nchips; ++i) {
                    const Box k{px0 + i * (pw + pg), 2.0f, pw, kHeader - 4.0f};
                    chip(g, k, pnames[i], pon[i]);
                    hit(k, HTogglePanel, i);
                }
            }
        }
        for (int i = 0; i < kViews; ++i) chip(g, {chipX(i), kChips, chipWidth(), kChipH}, viewName(i), view == i);

        auto drawVHandle = [&](float hx, float hy, float hh, int kind) {
            const Box hb{hx, hy, 6.0f, hh};
            g.setColor(drag_kind == kind ? c_accent : c_border);
            g.fillRoundedRect(hx + 2.0f, hy + hh * 0.5f - 14.0f, 2.0f, std::min(28.0f, hh * 0.4f), 1.0f);
            hit(hb, kind);
        };
        auto drawHHandle = [&](float hx, float hy, float hw, int kind) {
            const Box hb{hx, hy, hw, 6.0f};
            g.setColor(drag_kind == kind ? c_accent : c_border);
            g.fillRoundedRect(hx + hw * 0.5f - 14.0f, hy + 2.0f, std::min(28.0f, hw * 0.4f), 2.0f, 1.0f);
            hit(hb, kind);
        };

        if (view == List) drawList(g, W);
        else {
            const float sw = sideWidth();
            if (show_sidebar) {
                drawSidebar(g, {4.0f, kBodyTop, sw, bodyHeight()});
                drawVHandle(4.0f + sw, kBodyTop, bodyHeight(), HSplitSide);
            }
            const float x = show_sidebar ? sw + 10.0f : 4.0f, w = W - x - 4.0f, y = kBodyTop, h = bodyHeight();
            if (view == Lanes) drawLanes(g, {x, y, w, h});
            else if (view >= XY) drawCoords(g, {x, y, w, h});
            else {
                const bool top = show_lanes || show_coords;
                const float ch = show_console ? (top ? std::clamp(h * split_console, 44.0f, std::max(44.0f, h - 64.0f)) : h) : 0.0f;
                const float th = h - ch - (ch > 0.0f && top ? 6.0f : 0.0f);
                if (show_lanes && show_coords) {
                    const float cw = std::clamp(w * split_coord, 90.0f, std::max(90.0f, w - 90.0f));
                    drawLanes(g, {x, y, w - cw - 6.0f, th});
                    drawVHandle(x + w - cw - 6.0f, y, th, HSplitCoord);
                    drawCoords(g, {x + w - cw, y, cw, th});
                } else if (show_lanes) drawLanes(g, {x, y, w, th});
                else if (show_coords) drawCoords(g, {x, y, w, th});
                if (ch > 0.0f && top) drawHHandle(x, y + th, w, HSplitCon);
                if (ch > 0.0f) drawConsole(g, {x, y + h - ch, w, ch});
                if (!top && !show_console)
                    label(g, "all dash panels hidden - toggle addr, plot, xy or con above",
                          x + 12.0f, y + h * 0.5f, std::max(40.0f, w - 24.0f), 8.5f, c_dim);
            }
        }

        drawFooter(g, W, H);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    void drawFooter(gramsci::Graphics& g, float W, float H) {
        const double now = oh::nowSeconds();
        const bool warn = !hint.empty() && now - hint_time < 4.0;
        const std::string text = warn ? hint : !sel.empty() ? "sel " + sel : "click an address to select";
        label(g, text, 8.0f, H - kFooter * 0.5f, W - 54.0f, 7.0f, warn ? c_warn : c_dim);
        if (view == List) {
            label(g, "^", W - 38.0f, H - kFooter * 0.5f, 10.0f, 9.0f, scroll > 0 ? c_text : c_border);
            label(g, "v", W - 18.0f, H - kFooter * 0.5f, 10.0f, 9.0f,
                  scroll + listRows() < static_cast<int>(entries.size()) ? c_text : c_border);
            hit({W - 42.0f, H - kFooter, 18.0f, kFooter}, HListUp);
            hit({W - 22.0f, H - kFooter, 18.0f, kFooter}, HListDown);
        }
    }

    void drawList(gramsci::Graphics& g, float W) {
        const float bw = W - 16.0f;
        const float xs[6] = {8.0f, 8.0f + bw * 0.32f, 8.0f + bw * 0.44f, 8.0f + bw * 0.52f,
                             8.0f + bw * 0.71f, 8.0f + bw * 0.92f};
        const float ws[6] = {bw * 0.31f, bw * 0.11f, bw * 0.07f, bw * 0.18f, bw * 0.20f, bw * 0.08f};
        static const char* const head[6] = {"address", "types", "n", "last", "min..max", "Hz"};
        g.setColor(c_dim);
        for (int c = 0; c < 6; ++c) this->drawTextCY(g, head[c], xs[c], kBodyTop + 5.0f, ws[c], 7.0f);
        g.setColor(c_border);
        g.drawLine(8.0f, kBodyTop + kListHead + 1.0f, W - 8.0f, kBodyTop + kListHead + 1.0f, 1.0f);

        const int rows = listRows();
        for (int r = 0; r < rows; ++r) {
            const int idx = scroll + r;
            if (idx >= static_cast<int>(entries.size())) break;
            const oh::Entry& e = entries[static_cast<size_t>(idx)];
            const float y = kBodyTop + kListHead + r * kListRow;
            if (idx == selected_row || idx == hover) {
                g.setColor(c_accent.withAlpha(idx == selected_row ? 0.20f : 0.10f));
                g.fillRect(4.0f, y, W - 8.0f, kListRow);
            }
            g.setColor(idx == selected_row ? c_accent : c_text);
            this->drawTextCY(g, e.address, xs[0], y + kListRow * 0.5f, ws[0], 7.0f);
            g.setColor(c_dim);
            this->drawTextCY(g, e.types, xs[1], y + kListRow * 0.5f, ws[1], 7.0f);
            char buf[48];
            std::snprintf(buf, sizeof buf, "%llu", static_cast<unsigned long long>(e.count));
            this->drawTextCY(g, buf, xs[2], y + kListRow * 0.5f, ws[2], 7.0f);
            this->drawTextCY(g, oh::summary(e.last), xs[3], y + kListRow * 0.5f, ws[3], 7.0f);
            if (!e.mn.empty() && !e.mx.empty()) {
                const int k = firstNumericIndex(e);
                const int kk = k >= 0 ? k : 0;
                if (kk < static_cast<int>(e.mn.size()) && kk < static_cast<int>(e.mx.size()) &&
                    std::isfinite(e.mn[static_cast<size_t>(kk)]) && std::isfinite(e.mx[static_cast<size_t>(kk)]))
                    std::snprintf(buf, sizeof buf, "%.4g..%.4g", e.mn[static_cast<size_t>(kk)], e.mx[static_cast<size_t>(kk)]);
                else
                    std::snprintf(buf, sizeof buf, "-");
            } else {
                std::snprintf(buf, sizeof buf, "-");
            }
            this->drawTextCY(g, buf, xs[4], y + kListRow * 0.5f, ws[4], 7.0f);
            std::snprintf(buf, sizeof buf, "%.3g", e.rate);
            this->drawTextCY(g, buf, xs[5], y + kListRow * 0.5f, ws[5], 7.0f);
        }
    }

    void panelHead(gramsci::Graphics& g, const Box& b, const std::string& title) {
        g.setColor(c_well);
        g.fillRoundedRect(b.x, b.y, b.w, b.h, 4.0f);
        label(g, title, b.x + 6.0f, b.y + 8.0f, b.w - 12.0f, 7.0f, c_dim);
    }

    void arrows(gramsci::Graphics& g, float right, float y, int up, int down, bool canUp, bool canDown) {
        label(g, "^", right - 28.0f, y + 8.0f, 10.0f, 8.0f, canUp ? c_text : c_border);
        label(g, "v", right - 13.0f, y + 8.0f, 10.0f, 8.0f, canDown ? c_text : c_border);
        hit({right - 32.0f, y, 15.0f, kPanelHead}, up);
        hit({right - 17.0f, y, 15.0f, kPanelHead}, down);
    }

    struct TreeRow {
        bool is_folder = false;
        int depth = 0;
        std::string path;
        std::string label;
        int entry_idx = -1;
        int child_count = 0;
    };

    std::vector<TreeRow> buildTreeRows() const {
        std::vector<TreeRow> out;
        auto splitDirs = [](const std::string& addr, std::vector<std::string>& dirs, std::string& leaf) {
            dirs.clear();
            size_t i = 0;
            while (i < addr.size() && addr[i] == '/') ++i;
            std::vector<std::string> parts;
            while (i < addr.size()) {
                size_t j = addr.find('/', i);
                if (j == std::string::npos) j = addr.size();
                if (j > i) parts.push_back(addr.substr(i, j - i));
                i = j + 1;
            }
            if (parts.empty()) { leaf = addr; return; }
            leaf = parts.back();
            for (size_t k = 0; k + 1 < parts.size(); ++k) dirs.push_back(parts[k]);
        };

        std::vector<std::string> prev_dirs, dirs;
        std::string leaf;
        int blocked_depth = -1;
        for (size_t ei = 0; ei < entries.size(); ++ei) {
            splitDirs(entries[ei].address, dirs, leaf);
            size_t common = 0;
            while (common < prev_dirs.size() && common < dirs.size() && prev_dirs[common] == dirs[common]) ++common;
            if (blocked_depth >= 0) {
                if (static_cast<int>(common) > blocked_depth) {
                    // still inside the collapsed folder: increment its count
                    for (size_t r = out.size(); r-- > 0;) {
                        if (out[r].is_folder && out[r].depth == blocked_depth) { ++out[r].child_count; break; }
                    }
                    continue;
                }
                blocked_depth = -1;
            }
            for (size_t d = common; d < dirs.size(); ++d) {
                std::string p;
                for (size_t k = 0; k <= d; ++k) p += "/" + dirs[k];
                const bool is_col = collapsed_dirs.count(p) > 0;
                out.push_back({true, static_cast<int>(d), p, dirs[d] + "/", -1, is_col ? 1 : 0});
                if (is_col) {
                    blocked_depth = static_cast<int>(d);
                    break;
                }
            }
            if (blocked_depth >= 0) {
                prev_dirs = dirs;
                continue;
            }
            out.push_back({false, static_cast<int>(dirs.size()), entries[ei].address, leaf, static_cast<int>(ei), 0});
            prev_dirs = dirs;
        }
        return out;
    }

    // ---- sidebar: one row per address (nested tree) with its three boxes, and the inspector of the selected one
    void drawSidebar(gramsci::Graphics& g, const Box& b) {
        panelHead(g, b, "");
        const char* const cols[3] = {"chart-line", "chart-scatter", "list"};
        for (int k = 0; k < 3; ++k) {
            const float bx = b.x + 4.0f + k * 15.0f;
            g.setColor(c_text);
            g.drawLucideIcon(cols[k], bx, b.y + 2.0f, kBox, 1.1f);
            hit({bx - 2.0f, b.y, 15.0f, kPanelHead}, HNone, k);
        }
        label(g, "address", b.x + 56.0f, b.y + 8.0f, 40.0f, 7.0f, c_dim);
        const Box none{b.x + b.w - 50.0f, b.y + 1.5f, 46.0f, 12.0f};
        g.setColor(c_btn);
        g.fillRoundedRect(none.x, none.y, none.w, none.h, 3.0f);
        g.setColor(c_text);
        g.drawLucideIcon("square-x", none.x + 4.0f, none.y + 1.5f, 9.0f, 1.1f);
        label(g, "none", none.x + 17.0f, none.y + 6.0f, 28.0f, 7.0f, c_text);
        hit(none, HNone, -1);

        const auto trows = buildTreeRows();
        const int total = static_cast<int>(trows.size());
        const int rows = sideRows();
        scroll = std::clamp(scroll, 0, std::max(0, total - rows));
        list_scroll_total = total;

        const bool has_sb = total > rows;
        const float sb_w = has_sb ? 9.0f : 0.0f;
        if (has_sb) {
            const float list_h = rows * kRow;
            const Box sb{b.x + b.w - 8.0f, b.y + kPanelHead + 2.0f, 6.0f, std::max(12.0f, list_h - 4.0f)};
            g.setColor(c_well);
            g.fillRoundedRect(sb.x, sb.y, sb.w, sb.h, 3.0f);
            const float frac = static_cast<float>(rows) / static_cast<float>(total);
            const float th = std::max(14.0f, sb.h * frac);
            const float u = static_cast<float>(scroll) / static_cast<float>(std::max(1, total - rows));
            g.setColor(drag_kind == HListScroll ? c_accent : c_dim);
            g.fillRoundedRect(sb.x + 1.0f, sb.y + u * (sb.h - th), sb.w - 2.0f, th, 2.0f);
            hit(sb, HListScroll);
        }

        for (int r = 0; r < rows && scroll + r < total; ++r) {
            const TreeRow& tr = trows[static_cast<size_t>(scroll + r)];
            const float y = b.y + kPanelHead + r * kRow;
            const float indent = std::min(36.0f, static_cast<float>(tr.depth) * 8.0f);

            if (tr.is_folder) {
                const bool is_col = collapsed_dirs.count(tr.path) > 0;
                char lbl[96];
                if (is_col) std::snprintf(lbl, sizeof lbl, "> %s (%d)", tr.label.c_str(), tr.child_count);
                else std::snprintf(lbl, sizeof lbl, "v %s", tr.label.c_str());
                label(g, lbl, b.x + 54.0f + indent, y + kRow * 0.5f, b.w - 58.0f - indent - sb_w, 7.2f, c_dim);
                hit({b.x + 4.0f, y, b.w - 8.0f - sb_w, kRow}, HFolder, 0, tr.path);
                continue;
            }

            const oh::Entry& e = entries[static_cast<size_t>(tr.entry_idx)];
            const Cfg c = peek(e.address);
            const bool selected = e.address == sel;
            if (selected) {
                g.setColor(c_accent.withAlpha(0.22f));
                g.fillRect(b.x + 1.0f, y, b.w - 2.0f - sb_w, kRow);
            }
            const int n = numericCount(e);
            const bool can[3] = {n >= 1, n >= 2, true};
            const bool on[3] = {c.plot, c.coord, c.con};
            for (int k = 0; k < 3; ++k) {
                const float bx = b.x + 4.0f + k * 15.0f, by = y + (kRow - kBox) * 0.5f;
                if (on[k] && can[k]) {
                    g.setColor(colorOf(e.address));
                    g.fillRoundedRect(bx, by, kBox, kBox, 2.0f);
                } else {
                    g.setColor(can[k] ? c_dim : c_border);
                    g.strokeRoundedRect(bx + 0.5f, by + 0.5f, kBox - 1.0f, kBox - 1.0f, 2.0f, 1.0f);
                    if (!can[k]) g.drawLine(bx + 3.0f, by + kBox * 0.5f, bx + kBox - 3.0f, by + kBox * 0.5f, 1.0f);
                }
                hit({bx - 2.0f, y, 15.0f, kRow}, HBox, k, e.address);
            }
            const float tx = b.x + 56.0f + indent;
            const float tw = std::max(16.0f, b.w - 56.0f - indent - 42.0f - sb_w);
            label(g, tr.label, tx, y + kRow * 0.5f, tw, 7.5f, selected ? c_accent : c_text);
            label(g, e.types, b.x + b.w - 42.0f - sb_w, y + kRow * 0.5f, 38.0f, 7.0f, c_dim);
            hit({b.x + 52.0f, y, b.w - 52.0f - sb_w, kRow}, HRow, 0, e.address);
        }
        if (entries.empty()) label(g, "nothing at the inlet yet", b.x + 8.0f, b.y + 30.0f, b.w - 16.0f, 8.0f, c_dim);
        if (inspectorHeight() > 0.0f) drawInspector(g, {b.x, b.y + b.h - kInspector, b.w, kInspector});
    }

    void drawInspector(gramsci::Graphics& g, const Box& b) {
        g.setColor(c_border);
        g.drawLine(b.x, b.y, b.x + b.w, b.y, 1.0f);
        if (sel.empty()) {
            label(g, "select an address to set it", b.x + 6.0f, b.y + 14.0f, b.w - 12.0f, 7.0f, c_dim);
            return;
        }
        const Cfg c = peek(sel);
        const float lx = b.x + 6.0f, cx = b.x + 44.0f, cw = (b.w - 48.0f) / 3.0f;
        auto row = [&](float y, const char* name, const std::vector<const char*>& opts, int cur, int kind) {
            label(g, name, lx, y + 7.0f, 36.0f, 7.0f, c_dim);
            for (size_t i = 0; i < opts.size(); ++i) {
                const Box k{cx + i * cw, y, cw - 3.0f, 14.0f};
                chip(g, k, opts[i], static_cast<int>(i) == cur);
                hit(k, kind, static_cast<int>(i));
            }
        };
        float y = b.y + 4.0f;
        row(y, "style", {"line", "scatter", "bars"}, c.style, HStyle);
        // Color swatch on the left of the style label (click/drag to change hue)
        {
            const Box colb{lx + 24.0f, y + 2.0f, 11.0f, 10.0f};
            g.setColor(colorOf(sel));
            g.fillRoundedRect(colb.x, colb.y, colb.w, colb.h, 2.0f);
            hit(colb, HColor);
        }
        row(y + 17.0f, "persist", {"keep", "time", "value"}, c.persist, HPersist);
        {
            const float gw = (b.w - 48.0f) / 4.0f;
            label(g, "group", lx, y + 34.0f + 7.0f, 36.0f, 7.0f, c_dim);
            const char* const gopts[3] = {"pick", "pair", "3ple"};
            for (int i = 0; i < 3; ++i) {
                const Box k{cx + i * gw, y + 34.0f, gw - 3.0f, 14.0f};
                chip(g, k, gopts[i], c.group == i);
                hit(k, HGroup, i);
            }
            const Box kn{cx + 3 * gw, y + 34.0f, gw - 3.0f, 14.0f};
            char nt[24];
            if (typing_group) std::snprintf(nt, sizeof nt, "%s_", group_buf.c_str());
            else std::snprintf(nt, sizeof nt, "N:%d", c.group == Stride ? c.stride : (c.group == Pairs ? 2 : c.group == Triples ? 3 : 1));
            chip(g, kn, nt, typing_group || c.group == Stride);
            hit(kn, HGroupNum);
        }
        // axes and decay: drag up/down, or click to step
        y += 51.0f;
        const float aw = (b.w - 12.0f) / 5.0f;
        char t[40];
        for (int i = 0; i < 5; ++i) {
            const Box k{lx + i * aw, y, aw - 3.0f, 14.0f};
            if (i < 3) std::snprintf(t, sizeof t, "%c %d", "xyz"[i], i == 0 ? c.x : i == 1 ? c.y : c.z);
            else if (i == 3) std::snprintf(t, sizeof t, "%.3gs", c.decay);
            else if (c.ditem < 0) std::snprintf(t, sizeof t, "v self");
            else std::snprintf(t, sizeof t, "v %d", c.ditem);
            chip(g, k, t, false, i < 3 ? true : i == 3 ? c.persist != Keep : c.persist == Value);
            hit(k, i == 3 ? HDecay : HAxis, i == 4 ? 3 : i);
        }
        // one toggle per number of the list
        y += 18.0f;
        const Hist* h = histOf(sel);
        const int n = h ? static_cast<int>(h->width) : 0;
        label(g, "items", lx, y + 7.0f, 30.0f, 7.0f, c_dim);
        if (n <= 0) return;
        item_page = std::clamp(item_page, 0, (n - 1) / kItemChips);
        const auto mask = traceMask(c.traces, static_cast<size_t>(n));
        const bool paged = n > kItemChips;
        const float iw = (b.w - 44.0f - (paged ? 16.0f : 4.0f)) / 8.0f;
        for (int k = 0; k < kItemChips; ++k) {
            const int i = item_page * kItemChips + k;
            if (i >= n) break;
            const Box q{cx + (k % 8) * iw, y + (k / 8) * 14.0f, iw - 2.0f, 12.0f};
            g.setColor(mask[static_cast<size_t>(i)] ? colorOf(sel, i) : c_btn);
            g.fillRoundedRect(q.x, q.y, q.w, q.h, 2.0f);
            std::snprintf(t, sizeof t, "%d", i);
            label(g, t, q.x + 2.0f, q.y + 6.0f, q.w - 2.0f, 6.0f, mask[static_cast<size_t>(i)] ? c_bg : c_dim);
            hit(q, HItem, i);
        }
        if (paged) {
            label(g, ">", b.x + b.w - 11.0f, y + 12.0f, 8.0f, 9.0f, c_text);
            hit({b.x + b.w - 14.0f, y, 14.0f, 28.0f}, HItemPage);
            std::snprintf(t, sizeof t, "/%d", n);
            label(g, t, lx, y + 20.0f, 34.0f, 6.0f, c_dim);
        }
    }

    // ---- time lanes: one per address with P
    void drawLanes(gramsci::Graphics& g, const Box& b) {
        panelHead(g, b, "");
        std::vector<std::string> list;
        for (const auto& e : entries)
            if (peek(e.address).plot && histOf(e.address) && histOf(e.address)->any) list.push_back(e.address);
        char t[64];
        std::snprintf(t, sizeof t, "time  %.3g s", span);
        label(g, t, b.x + 6.0f, b.y + 8.0f, 100.0f, 7.0f, c_dim);
        if (list.empty()) {
            label(g, entries.empty() ? "connect outlet 1 of [gr.osc.receive] to the inlet" : "tick the time plot box of an address with numbers",
                  b.x + 10.0f, b.y + b.h * 0.5f, b.w - 20.0f, 8.5f, c_dim);
            return;
        }
        const float avail = b.h - kPanelHead - 2.0f;
        const int fit = std::max(1, static_cast<int>(avail / kMinLane));
        const int n = static_cast<int>(list.size());
        lane_scroll = std::clamp(lane_scroll, 0, std::max(0, n - fit));
        const int shown = std::min(n, fit);
        if (n > fit) arrows(g, b.x + b.w, b.y, HLaneUp, HLaneDown, lane_scroll > 0, lane_scroll + fit < n);
        const float lh = avail / shown;
        for (int i = 0; i < shown; ++i)
            drawLane(g, list[static_cast<size_t>(lane_scroll + i)], {b.x + 2.0f, b.y + kPanelHead + i * lh, b.w - 4.0f, lh - 2.0f});
    }

    void drawLane(gramsci::Graphics& g, const std::string& a, const Box& b) {
        const Cfg c = peek(a);
        const Hist& h = *histOf(a);
        g.setColor(a == sel ? c_accent.withAlpha(0.10f) : c_bg.withAlpha(0.55f));
        g.fillRoundedRect(b.x, b.y, b.w, b.h, 3.0f);
        label(g, a, b.x + 5.0f, b.y + 7.0f, b.w * 0.42f, 7.5f, colorOf(a));
        if (!h.s.empty()) {
            std::string last;
            char v[24];
            for (size_t i = 0; i < h.s.back().v.size() && last.size() < 120; ++i) {
                if (!std::isfinite(h.s.back().v[i])) continue;
                std::snprintf(v, sizeof v, "%.4g ", h.s.back().v[i]);
                last += v;
            }
            label(g, last, b.x + b.w * 0.46f, b.y + 7.0f, std::max(10.0f, b.w * 0.52f - 36.0f), 7.0f, c_dim);
        }
        const Box rk{b.x + b.w - 34.0f, b.y + 2.0f, 30.0f, 11.0f};
        chip(g, rk, c.fixed_range ? "fix" : "auto", c.fixed_range);
        hit(rk, HRange, 0, a);
        hit({b.x, b.y, std::max(10.0f, b.w - 36.0f), 14.0f}, HRow, 0, a);
        const Box p{b.x + 32.0f, b.y + 15.0f, b.w - 36.0f, b.h - 18.0f};
        if (p.w < 20.0f || p.h < 10.0f || h.s.empty()) return;
        const size_t items = h.width;
        const auto mask = traceMask(c.traces, items);
        const double now = refTime(), t0 = now - span;

        // vertical range of this lane
        double lo = 1e30, hi = -1e30;
        if (c.fixed_range && c.rmin < c.rmax) { lo = c.rmin; hi = c.rmax; }
        else if (has_min && has_max && fixed_min < fixed_max) { lo = fixed_min; hi = fixed_max; }
        else {
            for (const auto& s : h.s) {
                if (c.style != Bars && s.t < t0) continue;
                for (size_t i = 0; i < s.v.size() && i < items; ++i) {
                    if (!mask[i] || !std::isfinite(s.v[i])) continue;
                    lo = std::min(lo, static_cast<double>(s.v[i]));
                    hi = std::max(hi, static_cast<double>(s.v[i]));
                }
            }
            if (lo > hi) { lo = -1.0; hi = 1.0; }
            if (c.style == Bars) { lo = std::min(lo, 0.0); hi = std::max(hi, 0.0); }
            if (hi - lo < 1e-9) { lo -= 0.5; hi += 0.5; }
            const double pad = (hi - lo) * 0.06;
            lo -= pad;
            hi += pad;
        }
        h.lane_lo = lo;
        h.lane_hi = hi;
        auto yOf = [&](float v) {
            return p.y + p.h - static_cast<float>((std::clamp(static_cast<double>(v), lo, hi) - lo) / (hi - lo)) * p.h;
        };
        g.setColor(c_grid);
        for (int i = 0; i <= 2; ++i) g.drawLine(p.x, p.y + p.h * i * 0.5f, p.x + p.w, p.y + p.h * i * 0.5f, 1.0f);
        char t[32];
        std::snprintf(t, sizeof t, "%.3g", hi);
        label(g, t, b.x + 3.0f, p.y + 3.0f, 28.0f, 6.0f, c_dim);
        std::snprintf(t, sizeof t, "%.3g", lo);
        label(g, t, b.x + 3.0f, p.y + p.h - 3.0f, 28.0f, 6.0f, c_dim);

        if (c.style == Bars) {             // the last list against the index
            const Sample& s = h.s.back();
            const size_t n = std::min(items, s.v.size());
            std::vector<size_t> idx;
            for (size_t i = 0; i < n; ++i)
                if (mask[i] && std::isfinite(s.v[i])) idx.push_back(i);
            if (idx.empty()) return;
            const float bw = p.w / idx.size(), zero = yOf(0.0f);
            for (size_t k = 0; k < idx.size(); ++k) {
                const float v = s.v[idx[k]], yv = yOf(v);
                const float al = alphaOf(c, h, s, now, v, itemMax(h, idx[k]));
                if (al <= 0.0f) continue;
                g.setColor(colorOf(a, static_cast<int>(idx[k] % 8)).withAlpha(al));
                g.fillRect(p.x + k * bw + 0.5f, std::min(yv, zero), std::max(1.0f, bw - 1.0f), std::max(1.0f, std::fabs(yv - zero)));
            }
            return;
        }

        size_t first = 0;
        while (first < h.s.size() && h.s[first].t < t0) ++first;
        const size_t count = h.s.size() - first;
        size_t selected = 0;
        for (size_t i = 0; i < items; ++i) selected += mask[i] ? 1 : 0;
        if (!count || !selected) return;
        const size_t drawn = std::min<size_t>(selected, 64);
        const size_t stride = std::max<size_t>(1, count / std::max<size_t>(40, 2 * kBudget / drawn));
        size_t k = 0;
        for (size_t i = 0; i < items && k < drawn; ++i) {
            if (!mask[i]) continue;
            ++k;
            const gramsci::Color col = colorOf(a, static_cast<int>(i));
            gramsci::Path path;
            bool started = false;
            float px = 0.0f, py = 0.0f;
            for (size_t j = (h.s.size() - 1 - first) % stride + first; j < h.s.size(); j += stride) {
                const Sample& s = h.s[j];
                if (i >= s.v.size() || !std::isfinite(s.v[i])) { started = false; continue; }
                const float v = s.v[i];
                const float mx = p.x + static_cast<float>(std::clamp((s.t - t0) / span, 0.0, 1.0)) * p.w, my = yOf(v);
                const float al = alphaOf(c, h, s, now, v, itemMax(h, i));
                if (al <= 0.0f) { started = false; continue; }
                if (c.style == Scatter) {
                    g.setColor(col.withAlpha(al));
                    g.fillRect(mx - 1.5f, my - 1.5f, 3.0f, 3.0f);
                } else if (c.persist == Keep) {
                    if (!started) path.moveTo(mx, my);
                    else path.lineTo(mx, my);
                } else if (started) {
                    g.setColor(col.withAlpha(al));
                    g.drawLine(px, py, mx, my, 1.4f);
                }
                if (c.style == Line && c.persist == Keep && !started) path.moveTo(mx, my);
                started = true;
                px = mx;
                py = my;
            }
            if (c.style == Line && c.persist == Keep) {
                g.setColor(col);
                g.strokePath(path, 1.4f);
            }
        }
    }

    // ---- coordinates
    // the points of one message: the picked axes, or the whole list read in pairs or triples
    static void pointsOf(const Cfg& c, const Sample& s, std::vector<Pt>& out) {
        out.clear();
        auto at = [&](int i) {
            return (i >= 0 && static_cast<size_t>(i) < s.v.size()) ? s.v[static_cast<size_t>(i)]
                                                                    : std::numeric_limits<float>::quiet_NaN();
        };
        auto add = [&](float x, float y, float z) {
            if (std::isfinite(x) && std::isfinite(y)) out.push_back({x, y, std::isfinite(z) ? z : 0.0f, 1.0f});
        };
        if (c.group == Pick) add(at(c.x), at(c.y), at(c.z));
        else if (c.group == Stride) {
            const int step = std::max(2, c.stride);
            for (int i = 0; i + step <= static_cast<int>(s.v.size()); i += step)
                add(at(i + c.x), at(i + c.y), step >= 3 ? at(i + c.z) : 0.0f);
        } else {
            const int step = c.group == Pairs ? 2 : 3;
            const int ox = c.x % step, oy = c.y % step, oz = c.z % step;
            for (int i = 0; i + step <= static_cast<int>(s.v.size()); i += step)
                add(at(i + ox), at(i + oy), step == 3 ? at(i + oz) : 0.0f);
        }
    }

    // az (deg, 0 front, + left), rho, el (deg) -> x right, y front, z up
    static Pt fromSpherical(const Pt& p) {
        const float k = 3.14159265f / 180.0f;
        return {-p.y * std::cos(p.z * k) * std::sin(p.x * k), p.y * std::cos(p.z * k) * std::cos(p.x * k),
                p.y * std::sin(p.z * k), p.a};
    }

    // visible points of an address, newest first, grouped by message
    std::vector<std::vector<Pt>> cloudOf(const std::string& a) {
        const Cfg c = peek(a);
        const Hist& h = *histOf(a);
        std::vector<std::vector<Pt>> out;
        const double now = refTime(), t0 = now - span;
        std::vector<Pt> pts;
        float ownmax = 1e-9f;
        if (c.persist == Value && c.ditem < 0) {
            for (const auto& s : h.s) {
                pointsOf(c, s, pts);
                for (const Pt& q : pts) ownmax = std::max(ownmax, std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z));
            }
        }
        int budget = kBudget;
        for (size_t j = h.s.size(); j-- > 0 && budget > 0;) {
            const Sample& s = h.s[j];
            // keep: the whole history; otherwise only the living points
            if (c.persist != Keep && now - s.t > c.decay) break;
            if (c.persist == Keep && c.style == Line && c.group == Pick && s.t < t0) break;
            pointsOf(c, s, pts);
            std::vector<Pt> frame;
            for (Pt q : pts) {
                q.a = alphaOf(c, h, s, now, std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z), ownmax);
                if (q.a > 0.0f) { frame.push_back(q); --budget; }
            }
            if (c.group != Pick && c.persist == Keep && c.style == Line) { out.push_back(frame); break; }
            if (!frame.empty()) out.push_back(std::move(frame));
        }
        return out;
    }

    void drawCoords(gramsci::Graphics& g, const Box& b) {
        panelHead(g, b, "");
        const char* const modes[3] = {"xy", "polar", "3d"};
        for (int i = 0; i < 3; ++i) {
            const Box k{b.x + 4.0f + i * 38.0f, b.y + 2.0f, 35.0f, 13.0f};
            chip(g, k, modes[i], coords == XY + i);
            hit(k, HCoords, XY + i);
        }
        if (coords == XY) {
            const Box k{b.x + b.w - 34.0f, b.y + 2.0f, 30.0f, 13.0f};
            const bool locked = has_xrange || has_yrange;
            chip(g, k, locked ? "fix" : "auto", locked);
            hit(k, HXYLock);
            if (b.w >= 210.0f) {
                const Box k01{b.x + b.w - 66.0f, b.y + 2.0f, 29.0f, 13.0f};
                const bool is01 = has_xrange && has_yrange && std::fabs(xy_xmin) < 1e-4 && std::fabs(xy_xmax - 1.0) < 1e-4 &&
                                  std::fabs(xy_ymin) < 1e-4 && std::fabs(xy_ymax - 1.0) < 1e-4;
                chip(g, k01, "0..1", is01);
                hit(k01, HXY01);
                const Box kpm{b.x + b.w - 94.0f, b.y + 2.0f, 25.0f, 13.0f};
                const bool ispm = has_xrange && has_yrange && std::fabs(xy_xmin + 1.0) < 1e-4 && std::fabs(xy_xmax - 1.0) < 1e-4 &&
                                  std::fabs(xy_ymin + 1.0) < 1e-4 && std::fabs(xy_ymax - 1.0) < 1e-4;
                chip(g, kpm, "+-1", ispm);
                hit(kpm, HXYPM1);
            }
        } else if (coords == Space) {
            const Box k{b.x + 4.0f + 3 * 38.0f + 6.0f, b.y + 2.0f, 35.0f, 13.0f};
            chip(g, k, "sph", sph);
            hit(k, HSph);
        }
        std::vector<std::string> list;
        for (const auto& e : entries) {
            const Hist* h = histOf(e.address);
            if (peek(e.address).coord && h && h->numbers >= 2) list.push_back(e.address);
        }
        const Box p{b.x + 4.0f, b.y + kPanelHead + 3.0f, b.w - 8.0f, b.h - kPanelHead - 7.0f};
        if (p.w < 40.0f || p.h < 40.0f) return;
        if (list.empty()) {
            label(g, "tick the coordinate box of an address with 2 or more numbers", p.x + 6.0f, p.y + p.h * 0.5f, p.w - 12.0f, 8.0f, c_dim);
            return;
        }
        std::vector<std::vector<std::vector<Pt>>> clouds;
        for (const auto& a : list) {
            auto cl = cloudOf(a);
            if (coords == Space && sph)
                for (auto& f : cl) for (auto& q : f) q = fromSpherical(q);
            clouds.push_back(std::move(cl));
        }
        bool fixed = has_min && has_max && fixed_min < fixed_max;
        double addr_min = 1e30, addr_max = -1e30;
        if (!fixed && !list.empty()) {
            bool all_fixed = true;
            for (const auto& a : list) {
                const Cfg c = peek(a);
                if (!c.fixed_range || !(c.rmin < c.rmax)) { all_fixed = false; break; }
                addr_min = std::min(addr_min, c.rmin);
                addr_max = std::max(addr_max, c.rmax);
            }
            if (all_fixed && addr_min < addr_max) fixed = true;
        }
        double lox = 1e30, hix = -1e30, loy = 1e30, hiy = -1e30, reach = 1e-9;
        for (const auto& cl : clouds)
            for (const auto& f : cl)
                for (const Pt& q : f) {
                    lox = std::min<double>(lox, q.x); hix = std::max<double>(hix, q.x);
                    loy = std::min<double>(loy, q.y); hiy = std::max<double>(hiy, q.y);
                    reach = std::max<double>(reach, std::max({std::fabs(q.x), std::fabs(q.y), std::fabs(q.z)}));
                }
        if (lox > hix) { lox = loy = -1.0; hix = hiy = 1.0; }
        const float padB = (coords == XY) ? 14.0f : 0.0f;
        const float side = std::min(p.w, p.h - padB);
        const float cx = p.x + p.w * 0.5f, cy = p.y + (p.h - padB) * 0.5f;
        char t[64];

        // xy: one square range for both axes by default, or independent xrange / yrange when set
        const float half = std::max(10.0f, side * 0.5f - 14.0f);
        double lo = std::min(lox, loy), hi = std::max(hix, hiy);
        if (fixed) {
            lo = (has_min && has_max && fixed_min < fixed_max) ? fixed_min : addr_min;
            hi = (has_min && has_max && fixed_min < fixed_max) ? fixed_max : addr_max;
        } else {
            if (hi - lo < 1e-9) { lo -= 0.5; hi += 0.5; }
            const double pad = (hi - lo) * 0.08;
            lo -= pad;
            hi += pad;
        }
        double xlo = lo, xhi = hi, ylo = lo, yhi = hi;
        if (has_xrange && xy_xmin < xy_xmax) { xlo = xy_xmin; xhi = xy_xmax; }
        if (has_yrange && xy_ymin < xy_ymax) { ylo = xy_ymin; yhi = xy_ymax; }
        last_xy_xlo = xlo; last_xy_xhi = xhi;
        last_xy_ylo = ylo; last_xy_yhi = yhi;
        const double extent = fixed ? std::max(std::fabs(lo), std::fabs(hi)) : reach * 1.1;
        const float R = side * 0.5f - 12.0f;
        const float k3 = static_cast<float>(3.14159265 / 180.0);
        auto project3 = [&](float x, float y, float z) {
            const float u = static_cast<float>(x * std::cos(yaw * k3) - y * std::sin(yaw * k3));
            const float d = static_cast<float>(x * std::sin(yaw * k3) + y * std::cos(yaw * k3));
            const float v = static_cast<float>(z * std::cos(pitch * k3) + d * std::sin(pitch * k3));
            const float s = static_cast<float>(side * 0.33 / extent);
            return Pt{cx + u * s, cy - v * s, 0.0f, 1.0f};
        };
        auto screen = [&](const Pt& q) {
            if (coords == XY) {
                const float u = static_cast<float>((std::clamp<double>(q.x, xlo, xhi) - xlo) / (xhi - xlo));
                const float v = static_cast<float>((std::clamp<double>(q.y, ylo, yhi) - ylo) / (yhi - ylo));
                return Pt{cx - half + u * 2.0f * half, cy + half - v * 2.0f * half, 0.0f, q.a};
            }
            if (coords == Polar) {
                const float az = static_cast<float>(std::clamp<double>(q.x, azmin, azmax)) * k3;
                const float rr = R * static_cast<float>(std::clamp(q.y / rhomax, 0.0, 1.0));
                return Pt{cx - rr * std::sin(az), cy - rr * std::cos(az), 0.0f, q.a};
            }
            Pt r = project3(q.x, q.y, q.z);
            r.a = q.a;
            return r;
        };

        g.setColor(c_grid);
        if (coords == XY) {
            for (int i = 0; i <= 4; ++i) {
                const float d = -half + half * 0.5f * i;
                g.drawLine(cx - half, cy + d, cx + half, cy + d, 1.0f);
                g.drawLine(cx + d, cy - half, cx + d, cy + half, 1.0f);
            }
            if (xlo == ylo && xhi == yhi) std::snprintf(t, sizeof t, "%.3g .. %.3g", xlo, xhi);
            else std::snprintf(t, sizeof t, "x %.3g..%.3g  y %.3g..%.3g", xlo, xhi, ylo, yhi);
            label(g, t, p.x + 4.0f, p.y + p.h - 17.0f, p.w - 8.0f, 6.5f, c_dim);

            // Single horizontal zoom fader controlling both X and Y scales
            const Box sz{p.x + 4.0f, p.y + p.h - 9.0f, std::max(20.0f, p.w - 8.0f), 7.0f};
            const double sp = std::max(xhi - xlo, yhi - ylo);
            const float u = static_cast<float>(std::clamp(std::log10(std::max(0.05, sp) / 0.1) / std::log10(200.0), 0.0, 1.0));
            g.setColor(c_well);
            g.fillRoundedRect(sz.x, sz.y, sz.w, sz.h, 3.0f);
            g.setColor((has_xrange || has_yrange) ? c_accent : c_dim);
            g.fillRoundedRect(sz.x + u * (sz.w - 12.0f), sz.y + 1.0f, 12.0f, sz.h - 2.0f, 2.0f);
            hit(sz, HXYZoom);
        } else if (coords == Polar) {
            for (int i = 1; i <= 4; ++i) {
                const float r = R * i / 4.0f;
                g.strokeEllipse(cx - r, cy - r, 2.0f * r, 2.0f * r, 1.0f);
            }
            for (int a = 0; a < 360; a += 30)
                g.drawLine(cx, cy, cx + R * std::sin(a * k3), cy - R * std::cos(a * k3), 1.0f);
            std::snprintf(t, sizeof t, "rho %.3g", rhomax);
            label(g, t, p.x + 2.0f, p.y + p.h - 5.0f, 80.0f, 6.5f, c_dim);
        } else {
            const float e = static_cast<float>(extent);
            for (int i = -2; i <= 2; ++i) {                      // the ground, z = 0
                const float d = e * i * 0.5f;
                const Pt a0 = project3(d, -e, 0), a1 = project3(d, e, 0), b0 = project3(-e, d, 0), b1 = project3(e, d, 0);
                g.drawLine(a0.x, a0.y, a1.x, a1.y, 1.0f);
                g.drawLine(b0.x, b0.y, b1.x, b1.y, 1.0f);
            }
            const Pt o = project3(0, 0, 0);
            const Pt ax[3] = {project3(e * 1.15f, 0, 0), project3(0, e * 1.15f, 0), project3(0, 0, e * 1.15f)};
            const char* const names[3] = {"x", "y", "z"};
            for (int i = 0; i < 3; ++i) {
                g.setColor(c_dim);
                g.drawLine(o.x, o.y, ax[i].x, ax[i].y, 1.0f);
                label(g, names[i], ax[i].x + 2.0f, ax[i].y, 12.0f, 7.0f, c_text);
            }
            std::snprintf(t, sizeof t, "+-%.3g  drag to turn", extent);
            label(g, t, p.x + 2.0f, p.y + p.h - 5.0f, 150.0f, 6.5f, c_dim);
            hit(p, H3D);
        }

        for (size_t n = 0; n < list.size(); ++n) {
            const Cfg c = peek(list[n]);
            const gramsci::Color col = colorOf(list[n]);
            const auto& cl = clouds[n];
            if (cl.empty()) continue;
            if (c.style == Line && c.group == Pick) {            // the trajectory
                gramsci::Path path;
                bool started = false;
                Pt prev{0, 0, 0, 0};
                for (size_t j = cl.size(); j-- > 0;) {
                    const Pt q = screen(cl[j].front());
                    if (c.persist == Keep) {
                        if (!started) path.moveTo(q.x, q.y);
                        else path.lineTo(q.x, q.y);
                    } else if (started) {
                        g.setColor(col.withAlpha(q.a));
                        g.drawLine(prev.x, prev.y, q.x, q.y, 1.4f);
                    }
                    started = true;
                    prev = q;
                }
                if (c.persist == Keep) {
                    g.setColor(col);
                    g.strokePath(path, 1.4f);
                }
            } else {
                for (size_t j = cl.size(); j-- > 0;) {
                    Pt prev{0, 0, 0, 0};
                    for (size_t i = 0; i < cl[j].size(); ++i) {
                        const Pt q = screen(cl[j][i]);
                        if (c.style == Line) {                   // a shape: the list in order
                            if (i) {
                                g.setColor(col.withAlpha(q.a));
                                g.drawLine(prev.x, prev.y, q.x, q.y, 1.4f);
                            }
                        } else if (c.style == Bars) {            // stems from the ground or the center
                            const Pt base = screen(coords == Space ? Pt{cl[j][i].x, cl[j][i].y, 0.0f, 1.0f}
                                                   : coords == XY ? Pt{cl[j][i].x, 0.0f, 0.0f, 1.0f}
                                                                  : Pt{cl[j][i].x, 0.0f, 0.0f, 1.0f});
                            g.setColor(col.withAlpha(q.a * 0.8f));
                            g.drawLine(base.x, base.y, q.x, q.y, 1.2f);
                        } else {
                            g.setColor(col.withAlpha(q.a));
                            g.fillRect(q.x - 1.5f, q.y - 1.5f, 3.0f, 3.0f);
                        }
                        prev = q;
                    }
                }
            }
            const Pt head = screen(cl.front().back());
            g.setColor(col.withAlpha(std::max(0.5f, head.a)));
            g.fillEllipse(head.x - 3.0f, head.y - 3.0f, 6.0f, 6.0f);
            const float ly = p.y + 6.0f + n * 10.0f;
            if (ly < p.y + p.h - 16.0f) label(g, list[n], p.x + p.w - 74.0f, ly, 72.0f, 6.5f, col);
        }
    }

    // ---- console
    void drawConsole(gramsci::Graphics& g, const Box& b) {
        panelHead(g, b, "console");
        const int rows = std::max(1, static_cast<int>((b.h - kPanelHead - 2.0f) / kConsoleRow));
        const int n = static_cast<int>(console.size());
        con_scroll = std::clamp(con_scroll, 0, std::max(0, n - rows));
        arrows(g, b.x + b.w, b.y, HConUp, HConDown, con_scroll < n - rows, con_scroll > 0);
        if (!n) {
            label(g, "tick the console box of an address to print its messages here", b.x + 8.0f, b.y + b.h * 0.5f + 5.0f, b.w - 16.0f, 7.5f, c_dim);
            return;
        }
        const int last = n - con_scroll, first = std::max(0, last - rows);
        const double now = refTime();
        char t[24];
        for (int i = first; i < last; ++i) {
            const Row& r = console[static_cast<size_t>(i)];
            const float y = b.y + kPanelHead + (i - first) * kConsoleRow + kConsoleRow * 0.5f;
            std::snprintf(t, sizeof t, "-%.1f", std::max(0.0, now - r.t));
            label(g, t, b.x + 6.0f, y, 36.0f, 7.0f, c_dim);
            const float aw = std::min(150.0f, b.w * 0.3f);
            label(g, r.address, b.x + 46.0f, y, aw, 7.0f, colorOf(r.address));
            label(g, r.text, b.x + 52.0f + aw, y, b.w - 60.0f - aw, 7.0f, c_text);
        }
    }

    // ------------------------------------------------------------------ mouse
    void warn(const std::string& t) {
        hint = t;
        hint_time = oh::nowSeconds();
    }

    void stepValue(int kind, int arg, int delta) {
        if (sel.empty() || !delta) return;
        Cfg& c = touch(sel);
        const Hist* h = histOf(sel);
        const int n = h ? static_cast<int>(h->width) : 256;
        if (kind == HDecay) c.decay = std::clamp(c.decay * std::pow(1.12, delta), 0.05, 600.0);
        else if (arg == 3) c.ditem = std::clamp(c.ditem + delta, -1, std::max(0, n - 1));
        else {
            int& v = arg == 0 ? c.x : arg == 1 ? c.y : c.z;
            v = std::clamp(v + delta, 0, std::max(0, n - 1));
        }
    }

    Box xy_zoom_box;
    void applyXYZoom(float px) {
        if (xy_zoom_box.w <= 0.0f) return;
        const float u = std::clamp((px - xy_zoom_box.x) / std::max(1.0f, xy_zoom_box.w), 0.0f, 1.0f);
        const double new_span = 0.1 * std::pow(200.0, static_cast<double>(u));
        if (!has_xrange) { xy_xmin = last_xy_xlo; xy_xmax = last_xy_xhi; has_xrange = true; }
        if (!has_yrange) { xy_ymin = last_xy_ylo; xy_ymax = last_xy_yhi; has_yrange = true; }
        const double cx = 0.5 * (xy_xmin + xy_xmax);
        const double cy = 0.5 * (xy_ymin + xy_ymax);
        xy_xmin = cx - 0.5 * new_span; xy_xmax = cx + 0.5 * new_span;
        xy_ymin = cy - 0.5 * new_span; xy_ymax = cy + 0.5 * new_span;
    }

    void mousePressed(float x, float y, int, int) {
        drag_kind = -1;
        const float W = static_cast<float>(width());
        if (y < kHeader && (!expanded || x >= W - 20.0f)) { setExpanded(!expanded); return; }
        if (!expanded) return;
        if (freezeHit(x, y)) { setFreeze(!freeze); repaint(gramsci::LAYER_ALL); return; }
        if (clearHit(x, y)) { clearAll(); repaint(gramsci::LAYER_ALL); return; }
        const int v = chipAt(x, y);
        if (v >= 0) { setView(v); repaint(gramsci::LAYER_ALL); return; }
        const Hit* found = nullptr;
        for (const Hit& h : hits)
            if (h.box.has(x, y)) { found = &h; break; }
        if (typing_group && (!found || found->kind != HGroupNum)) stopGroupTyping(true);
        if (!found) {
            if (view == List && y >= kBodyTop + kListHead) {
                const int idx = scroll + static_cast<int>((y - kBodyTop - kListHead) / kListRow);
                if (idx >= 0 && idx < static_cast<int>(entries.size()))
                    selectAddress(entries[static_cast<size_t>(idx)].address, true);
            }
            return;
        }
        const Hit q = *found;
        switch (q.kind) {
            case HBox: {
                int n = 0;
                for (const auto& e : entries)
                    if (e.address == q.address) n = numericCount(e);
                if (q.arg == 0 && n < 1) { warn(q.address + " has no numbers: only the console (list icon)"); break; }
                if (q.arg == 1 && n < 2) { warn(q.address + " needs 2 or more numbers for xy, polar and 3d"); break; }
                Cfg& c = touch(q.address);
                bool& f = q.arg == 0 ? c.plot : q.arg == 1 ? c.coord : c.con;
                f = !f;
                break;
            }
            case HNone:
                untickBoxes(q.arg);
                warn(q.arg < 0 ? "all boxes off" : std::string(q.arg == 0 ? "time plot" : q.arg == 1 ? "coordinates" : "console") + ": all off");
                break;
            case HRow: selectAddress(q.address, true); break;
            case HFolder:
                if (collapsed_dirs.count(q.address)) collapsed_dirs.erase(q.address);
                else collapsed_dirs.insert(q.address);
                break;
            case HListScroll: {
                list_scroll_box = q.box;
                drag_kind = HListScroll;
                const int max_s = std::max(0, list_scroll_total - sideRows());
                const float u = std::clamp((y - q.box.y) / std::max(1.0f, q.box.h), 0.0f, 1.0f);
                scroll = static_cast<int>(std::round(u * static_cast<float>(max_s)));
                break;
            }
            case HStyle: if (!sel.empty()) touch(sel).style = q.arg; break;
            case HPersist: if (!sel.empty()) touch(sel).persist = q.arg; break;
            case HGroup: if (!sel.empty()) touch(sel).group = q.arg; break;
            case HGroupNum: drag_kind = HGroupNum; drag_acc = 0.0f; drag_moved = false; break;
            case HItem: {
                const Hist* h = histOf(sel);
                if (!h) break;
                Cfg& c = touch(sel);
                auto m = traceMask(c.traces, h->width);
                if (static_cast<size_t>(q.arg) < m.size()) m[static_cast<size_t>(q.arg)] = !m[static_cast<size_t>(q.arg)];
                c.traces = maskText(m);
                break;
            }
            case HItemPage: {
                const Hist* h = histOf(sel);
                const int pages = h ? (static_cast<int>(h->width) + kItemChips - 1) / kItemChips : 1;
                item_page = (item_page + 1) % std::max(1, pages);
                break;
            }
            case HAxis: case HDecay: drag_kind = q.kind; drag_arg = q.arg; drag_acc = 0.0f; drag_moved = false; break;
            case HRange: {
                Cfg& c = touch(q.address);
                if (c.fixed_range) c.fixed_range = false;
                else if (const Hist* h = histOf(q.address); h && h->lane_lo < h->lane_hi) {
                    c.rmin = h->lane_lo;
                    c.rmax = h->lane_hi;
                    c.fixed_range = true;
                }
                break;
            }
            case HCoords: setCoords(q.arg); break;
            case HSph: sph = !sph; break;
            case HXYLock:
                if (has_xrange || has_yrange) {
                    has_xrange = has_yrange = false;
                    xrange_text = yrange_text = "auto";
                } else if (last_xy_xlo < last_xy_xhi && last_xy_ylo < last_xy_yhi) {
                    xy_xmin = last_xy_xlo; xy_xmax = last_xy_xhi;
                    xy_ymin = last_xy_ylo; xy_ymax = last_xy_yhi;
                    has_xrange = has_yrange = true;
                }
                break;
            case HXY01:
                xy_xmin = 0.0; xy_xmax = 1.0; xy_ymin = 0.0; xy_ymax = 1.0;
                has_xrange = has_yrange = true;
                break;
            case HXYPM1:
                xy_xmin = -1.0; xy_xmax = 1.0; xy_ymin = -1.0; xy_ymax = 1.0;
                has_xrange = has_yrange = true;
                break;
            case HColor:
                if (!sel.empty()) {
                    Cfg& c = touch(sel);
                    float cur = c.hue;
                    if (cur < 0.0f) {
                        int k = 0;
                        for (size_t i = 0; i < entries.size(); ++i)
                            if (entries[i].address == sel) k = static_cast<int>(i);
                        cur = std::fmod(0.56f + k * 0.381966f, 1.0f);
                    }
                    c.hue = std::fmod(cur + 0.125f, 1.0f);
                }
                break;
            case HXYZoom:
                xy_zoom_box = q.box;
                drag_kind = HXYZoom;
                applyXYZoom(x);
                break;
            case HListUp: scroll = std::max(0, scroll - 1); break;
            case HListDown: ++scroll; refreshCatalog(); break;
            case HLaneUp: --lane_scroll; break;
            case HLaneDown: ++lane_scroll; break;
            case HConUp: con_scroll += 4; break;
            case HConDown: con_scroll = std::max(0, con_scroll - 4); break;
            case H3D: drag_kind = H3D; break;
            case HTogglePanel:
                if (q.arg == 0) show_sidebar = !show_sidebar;
                else if (q.arg == 1) show_lanes = !show_lanes;
                else if (q.arg == 2) show_coords = !show_coords;
                else if (q.arg == 3) show_console = !show_console;
                break;
            case HSplitSide: case HSplitCoord: case HSplitCon: drag_kind = q.kind; break;
            default: break;
        }
        repaint(gramsci::LAYER_ALL);
    }

    void mouseDragged(float x, float y, float dx, float dy, int) {
        if (drag_kind == H3D) {
            yaw = std::fmod(yaw + dx * 0.6, 360.0);
            pitch = std::clamp(pitch + dy * 0.6, -90.0, 90.0);
        } else if (drag_kind == HAxis || drag_kind == HDecay) {
            drag_acc -= dy;
            const int steps = static_cast<int>(drag_acc / 6.0f);
            if (steps) {
                drag_acc -= steps * 6.0f;
                drag_moved = true;
                stepValue(drag_kind, drag_arg, steps);
            }
        } else if (drag_kind == HSplitSide) {
            const float W = std::max(1.0f, static_cast<float>(width()));
            const float sw = std::clamp(x - 4.0f, 120.0f, std::max(120.0f, W - 120.0f));
            split_side = sw / W;
        } else if (drag_kind == HSplitCoord) {
            const float W = static_cast<float>(width());
            const float sw = sideWidth();
            const float lx = show_sidebar ? sw + 10.0f : 4.0f;
            const float w = std::max(180.0f, W - lx - 4.0f);
            const float cw = std::clamp((lx + w) - x, 90.0f, std::max(90.0f, w - 90.0f));
            split_coord = cw / w;
        } else if (drag_kind == HSplitCon) {
            const float h = std::max(120.0f, bodyHeight());
            const float ch = std::clamp((kBodyTop + h) - y, 44.0f, std::max(44.0f, h - 64.0f));
            split_console = ch / h;
        } else if (drag_kind == HGroupNum) {
            drag_acc -= dy;
            const int steps = static_cast<int>(drag_acc / 6.0f);
            if (steps && !sel.empty()) {
                drag_acc -= steps * 6.0f;
                drag_moved = true;
                Cfg& c = touch(sel);
                const int cur = c.group == Stride ? c.stride : (c.group == Pairs ? 2 : c.group == Triples ? 3 : 1);
                applyGroupStride(c, std::clamp(cur + steps, 1, kMaxItems));
            }
        } else if (drag_kind == HListScroll) {
            const int max_s = std::max(0, list_scroll_total - sideRows());
            const float u = std::clamp((y - list_scroll_box.y) / std::max(1.0f, list_scroll_box.h), 0.0f, 1.0f);
            scroll = static_cast<int>(std::round(u * static_cast<float>(max_s)));
        } else if (drag_kind == HXYZoom) {
            applyXYZoom(x);
        } else return;
        repaint(gramsci::LAYER_ALL);
    }

    void mouseReleased(float, float, int) {
        if (drag_kind == HGroupNum && !drag_moved && !sel.empty()) {
            if (typing_group) stopGroupTyping(true);
            else {
                typing_group = true;
                group_buf.clear();
                if (!keymon_on) {
                    keymon_on = true;
                    gr_keymon::start();
                    clock_delay(key_clock, 15.0);
                }
            }
            repaint(gramsci::LAYER_ALL);
        } else if ((drag_kind == HAxis || drag_kind == HDecay) && !drag_moved) {       // a click steps once, and wraps
            if (!sel.empty()) {
                Cfg& c = touch(sel);
                const Hist* h = histOf(sel);
                const int n = h ? std::max(1, static_cast<int>(h->width)) : 1;
                if (drag_kind == HDecay) c.decay = c.decay >= 16.0 ? 0.25 : c.decay * 2.0;
                else if (drag_arg == 3) c.ditem = c.ditem + 1 >= n ? -1 : c.ditem + 1;
                else {
                    int& v = drag_arg == 0 ? c.x : drag_arg == 1 ? c.y : c.z;
                    v = (v + 1) % n;
                }
                repaint(gramsci::LAYER_ALL);
            }
        }
        drag_kind = -1;
    }

    void mouseMoved(float, float y, int) {
        int h = -1;
        if (view == List && y >= kBodyTop + kListHead) {
            const int idx = scroll + static_cast<int>((y - kBodyTop - kListHead) / kListRow);
            if (idx >= 0 && idx < static_cast<int>(entries.size())) h = idx;
        }
        if (h != hover && (h >= 0 || hover >= 0)) { hover = h; repaint(gramsci::LAYER_MAIN); }
    }
};

extern "C" void setup_gr0x2eosc0x2emonitor(void) {
    GrOscMonitor::registerClass("gr.osc.monitor", false, CLASS_DEFAULT);
}
extern "C" void setup_gr0x2eosc0x2emonitor0x7e(void) { setup_gr0x2eosc0x2emonitor(); }
