/**
 * @file patchbay_tilde.cpp
 * @brief gr.patchbay~ - signal matrix: any input channel to any output, with adjustable fades
 *
 * [gr.patchbay~ <inlets> <outputs>]: signal inlets (default 4) and outputs (default 4). Each inlet takes any number
 * of channels, and every channel that arrives is a row of the matrix, in order. One signal outlet per output or,
 * with @mc 1, a single multichannel outlet; a control outlet at the right.
 * A new object connects row n to output n.
 *
 * - Matrix: rows are inputs, columns are outputs. A click on a cell connects or disconnects it (drag to paint
 *   several); a click on the number of a column switches that output off or on without touching the connections.
 *   Each connection fades in and out on its own, and the cell shows the fade.
 * - Messages: <in> <out> <0|1> (a list, also "set"), output <out> <0|1>, clear, reset, mute 0|1, fadein ms,
 *   fadeout ms, fade ms (both), bang (reports the connections), theme, dark 0|1. Rows and outputs count from 0.
 * - Control outlet: "cell <in> <out> <0|1>" for every change made by hand or by message.
 */

#include "gramsci.hpp"
#include "gr_patchgrid.h"

#include <cstring>
#include <map>
#include <set>

class GrPatchbay : public gramsci::Object<GrPatchbay> {
public:
    static constexpr int kMax = 128;               // rows and outputs
    static constexpr float kLabelW = 30.0f;        // row names
    static constexpr float kHeadH = 15.0f;         // column numbers
    static constexpr float kCell = 18.0f;
    static constexpr float kPad = 5.0f;
    static constexpr float kMinSize = 40.0f;

    // routing (changed on Pd's thread, which also runs the DSP)
    int inlets = 4, outs = 4;
    bool mc = false;
    using Row = std::pair<int, int>;               // inlet, channel of its signal (both from 0)
    std::vector<Row> rows;
    std::map<Row, std::set<int>> edited;           // rows changed by the user: their outputs (from 0)
    std::set<int> off;                             // outputs switched off
    bool mute = false;
    float fadein_ms = 10.0f, fadeout_ms = 10.0f;

    // look
    bool user_sized = false;
    int expected_w = 0, expected_h = 0;
    bool dark = true;
    gramsci::Color c_bg, c_border, c_text, c_grid, c_on, c_off;
    gramsci::Color c_cell{0, 0, 0, 0};       // fill of the cells, for themes with a color between them

    // DSP
    float sr = 48000.0f;
    int block = 64;
    std::vector<t_sample*> in_vec, out_vec;
    std::vector<t_sample> scratch;                 // copy of the inputs: Pd may give an output the same memory
    std::vector<float> cur, tgt, step;             // gain of row r into output o: [r * outs + o]
    std::vector<int> active;                       // the entries of cur and tgt that are not both zero
    bool route_dirty = true;
    int fading = 0;                                // entries still on their way
    uint32_t blocks = 0, seen_blocks = 0;          // blocks computed, to know whether the DSP runs
    bool running = false;

    // mouse and GUI
    int paint = -1, paint_row = -1, paint_col = -1;
    bool was_fading = false;
    t_clock* gui_clock = nullptr;

    ~GrPatchbay() {
        stopRenderWorker();     // before the members it draws from are destroyed
        if (gui_clock) clock_free(gui_clock);
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        if (dark) {                                     // the colors of gr.buf~
            c_bg = Color(30, 34, 44, 255);      c_border = Color(55, 62, 78, 255);
            c_text = Color(150, 160, 180, 255); c_grid = Color(48, 55, 70, 180);
            c_on = Color(245, 195, 60, 255);    c_off = Color(230, 60, 70, 255);
            c_cell = Color(0, 0, 0, 0);
        } else {
            c_bg = Color(240, 242, 246, 255);   c_border = Color(195, 200, 210, 255);
            c_text = Color(80, 90, 110, 255);   c_grid = Color(220, 225, 235, 180);
            c_on = Color(230, 160, 30, 255);    c_off = Color(210, 50, 60, 255);
            c_cell = Color(0, 0, 0, 0);
        }
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;  c_border = t.border;  c_grid = t.grid;
        c_text = t.text;  c_on = t.accent;  c_off = t.rec;
        c_cell = gramsci::Color(0, 0, 0, 0);
        if (t.hasGap) {             // light (or other) space between the cells: they get a fill of their own
            c_bg = t.gap;
            c_cell = t.well;
            c_grid = t.grid;
            const bool lightGap = 0.299f * t.gap.r + 0.587f * t.gap.g + 0.114f * t.gap.b > 128.0f;
            if (lightGap == (0.299f * t.text.r + 0.587f * t.text.g + 0.114f * t.text.b > 128.0f)) c_text = t.surface;
        }
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        inlets = clampi(p.getFloat("inlets", p.getPositionalFloat(0, 4.0f)), 1, kMax);
        outs = clampi(p.getFloat("outs outputs", p.getPositionalFloat(1, static_cast<float>(inlets))), 1, kMax);
        mc = p.getBool("mc", false);
        mute = p.getBool("mute", false);
        const float fade = p.getFloat("fade ramp", 10.0f);
        fadein_ms = clampMs(p.getFloat("fadein", fade));
        fadeout_ms = clampMs(p.getFloat("fadeout", fade));
        sr = std::max(1.0f, sys_getsr());
        listRows(std::vector<int>(static_cast<size_t>(inlets), 1));

        setTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);

        createDspOutlets(mc ? 1 : outs, 1);
        for (int i = 1; i < inlets; ++i) inlet_new(&hdr.pd, &hdr.pd.ob_pd, &s_signal, &s_signal);
        hdr.siginlets = inlets;
        hdr.inlets = inlets;

        setResizable(true, static_cast<int>(kMinSize), static_cast<int>(kMinSize), false);
        const float w = p.getFloat("width w", 0.0f), h = p.getFloat("height h", 0.0f);
        user_sized = w > 0.0f || h > 0.0f;
        sizeTo(w > 0.0f ? w : autoWidth(), h > 0.0f ? h : autoHeight());

        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrPatchbay::onGuiTick));
        clock_delay(gui_clock, 33.0);
    }

    // one row per channel of each inlet
    void listRows(const std::vector<int>& widths) {
        rows.clear();
        for (size_t i = 0; i < widths.size(); ++i)
            for (int s = 0; s < widths[i] && rows.size() < static_cast<size_t>(kMax); ++s)
                rows.push_back({static_cast<int>(i), s});
    }

    bool connected(int r, int o) const {
        const auto it = edited.find(rows[static_cast<size_t>(r)]);
        return it != edited.end() ? it->second.count(o) != 0 : o == r;
    }

    // -------------------------------------------------------------------- DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0f;
        block = sp[0]->s_n;
        std::vector<int> widths;
        for (int i = 0; i < inlets; ++i) widths.push_back(std::max(1, static_cast<int>(sp[i]->s_nchans)));
        listRows(widths);
        const size_t n = static_cast<size_t>(block);
        in_vec.assign(rows.size(), nullptr);
        for (size_t r = 0; r < rows.size(); ++r) in_vec[r] = sp[rows[r].first]->s_vec + rows[r].second * block;
        out_vec.assign(static_cast<size_t>(outs), nullptr);
        t_signal** first = sp + inlets;
        if (mc) {
            signal_setmultiout(&first[0], outs);
            for (int o = 0; o < outs; ++o) out_vec[static_cast<size_t>(o)] = first[0]->s_vec + o * block;
        } else {
            for (int o = 0; o < outs; ++o) {
                signal_setmultiout(&first[o], 1);
                out_vec[static_cast<size_t>(o)] = first[o]->s_vec;
            }
        }
        scratch.assign(rows.size() * n, 0.0f);
        cur.assign(rows.size() * static_cast<size_t>(outs), 0.0f);
        tgt = cur;
        step = cur;
        active.clear();
        active.reserve(cur.size());      // filled on the audio thread without allocating
        computeTargets(false);           // a new graph starts at the target, without a fade
        route_dirty = false;
        repaint(gramsci::LAYER_ALL);
        dsp_add(&GrPatchbay::performCallback, 1, this);
    }

    // gains wanted; each one that changes gets the step of its own fade
    void computeTargets(bool fade) {
        const float up = fade ? fadein_ms * 0.001f * sr : 0.0f, down = fade ? fadeout_ms * 0.001f * sr : 0.0f;
        const int nr = static_cast<int>(cur.size()) / outs;
        for (int r = 0; r < nr; ++r) {
            for (int o = 0; o < outs; ++o) {
                const size_t k = static_cast<size_t>(r * outs + o);
                const float want = !mute && !off.count(o) && connected(r, o) ? 1.0f : 0.0f;
                const float samples = want > cur[k] ? up : down;
                if (samples < 1.0f) cur[k] = want;
                else if (want != tgt[k] || step[k] == 0.0f) step[k] = (want - cur[k]) / samples;
                tgt[k] = want;
            }
        }
        listActive();
    }

    // the connections that sound now or are going to: only they are walked by each block
    void listActive() {
        active.clear();
        fading = 0;
        for (size_t k = 0; k < cur.size(); ++k) {
            if (cur[k] != tgt[k]) ++fading;
            if (cur[k] != 0.0f || tgt[k] != 0.0f) active.push_back(static_cast<int>(k));
        }
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPatchbay*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const int n = block;
        ++blocks;
        for (size_t r = 0; r < in_vec.size(); ++r)
            std::memcpy(scratch.data() + r * static_cast<size_t>(n), in_vec[r], static_cast<size_t>(n) * sizeof(t_sample));
        if (route_dirty) {
            route_dirty = false;
            computeTargets(true);
        }
        for (t_sample* v : out_vec) std::fill(v, v + n, 0.0f);
        bool arrived = false;
        for (const int route : active) {
            const size_t k = static_cast<size_t>(route);
            const t_sample* in = scratch.data() + static_cast<size_t>(route / outs) * static_cast<size_t>(n);
            t_sample* out = out_vec[static_cast<size_t>(route % outs)];
            float g = cur[k];
            const float want = tgt[k];
            if (g == want) {
                for (int s = 0; s < n; ++s) out[s] += g * in[s];
                continue;
            }
            const float inc = step[k];
            for (int s = 0; s < n; ++s) {
                if (g != want) {
                    g += inc;
                    if ((inc > 0.0f && g >= want) || (inc < 0.0f && g <= want) || inc == 0.0f) g = want;
                }
                out[s] += g * in[s];
            }
            cur[k] = g;
            arrived = arrived || g == want;
        }
        if (arrived) listActive();
    }

    // ---------------------------------------------------------------- drawing
    gramsci::PatchGrid grid() const {
        gramsci::PatchGrid G;
        G.x = kLabelW;
        G.y = kHeadH + 2.0f;
        G.head = kHeadH;
        G.cols = outs;
        G.rows = std::max(1, static_cast<int>(rows.size()));
        G.w = std::max(1.0f, static_cast<float>(width()) - G.x - kPad);
        G.h = std::max(1.0f, static_cast<float>(height()) - G.y - kPad);
        return G;
    }

    // "3", or "2.1" for the channels of a multichannel inlet
    std::string rowName(int r) const {
        const Row& row = rows[static_cast<size_t>(r)];
        const bool several = row.second > 0 || (r + 1 < static_cast<int>(rows.size()) &&
                                                rows[static_cast<size_t>(r + 1)].first == row.first);
        if (inlets == 1) return std::to_string(row.second);
        return several ? std::to_string(row.first) + "." + std::to_string(row.second)
                       : std::to_string(row.first);
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        const gramsci::PatchGrid G = grid();
        const gramsci::PatchGrid::Colors colors{c_text, c_grid, c_on, c_off, c_cell};
        auto text = [&](const std::string& t, float x, float cy, float fs) { drawTextCY(g, t, x, cy, textWidth(t, fs) + 4.0f, fs); };
        g.setColor(mute ? c_off : c_text.withAlpha(0.7f));
        g.drawLucideIcon(mute ? "volume-x" : "move-right", 8.0f, 3.0f, 11.0f, 1.3f, false);
        auto measure = [&](const std::string& t, float fs) { return textWidth(t, fs); };
        G.drawHeader(g, colors, [&](int k) { return off.count(k) != 0; }, measure, text);
        const float ch = G.cellHeight();
        if (ch >= 8.0f) {
            const float fs = std::clamp(ch * 0.55f, 6.0f, 9.0f);
            for (int r = 0; r < static_cast<int>(rows.size()); ++r) {
                const std::string t = rowName(r);
                g.setColor(c_text.withAlpha(0.9f));
                text(t, G.x - 5.0f - textWidth(t, fs), G.y + (static_cast<float>(r) + 0.5f) * ch, fs);
            }
        }
        // while the DSP runs a cell shows its fade; a connection that does not sound stays drawn
        const bool live = running && cur.size() == rows.size() * static_cast<size_t>(outs);
        G.drawCells(g, colors,
                    [&](int r, int o) {
                        if (r >= static_cast<int>(rows.size())) return 0.0f;
                        const bool on = connected(r, o);
                        if (!live || mute || off.count(o)) return on ? 1.0f : 0.0f;
                        return cur[static_cast<size_t>(r * outs + o)];
                    },
                    [&](int o) { return mute || off.count(o) != 0; });
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int) {
        paint = -1;
        if (x < kLabelW && y < kHeadH + 2.0f) {            // the corner: mute
            setMute(!mute);
            return;
        }
        const gramsci::PatchGrid G = grid();
        int r = 0, c = 0;
        if (rows.empty() || !G.hit(x, y, r, c)) return;
        if (r < 0) {
            setOutput(c, off.count(c) != 0);
            return;
        }
        paint = connected(r, c) ? 0 : 1;
        paint_row = r;
        paint_col = c;
        setCell(r, c, paint == 1);
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (paint < 0 || rows.empty()) return;
        int r = 0, c = 0;
        grid().nearest(x, y, r, c);
        if (r == paint_row && c == paint_col) return;
        paint_row = r;
        paint_col = c;
        setCell(r, c, paint == 1);
    }

    void mouseReleased(float, float, int) { paint = -1; }

    // ---------------------------------------------------------------- changes
    void changed() {
        route_dirty = true;
        repaint(gramsci::LAYER_ALL);
    }

    void report(int r, int o, bool on) {
        if (restoringState()) return;
        t_atom a[3];
        SETFLOAT(&a[0], static_cast<float>(r));
        SETFLOAT(&a[1], static_cast<float>(o));
        SETFLOAT(&a[2], on ? 1.0f : 0.0f);
        outletAnything(ctrlOutlet(), gensym("cell"), 3, a);
    }

    void setCell(int r, int o, bool on) {
        if (r < 0 || r >= static_cast<int>(rows.size()) || o < 0 || o >= outs) return;
        if (connected(r, o) == on) return;
        std::set<int> now;
        for (int k = 0; k < outs; ++k)
            if (connected(r, k)) now.insert(k);
        if (on) now.insert(o);
        else now.erase(o);
        edited[rows[static_cast<size_t>(r)]] = now;
        changed();
        report(r, o, on);
    }

    void setOutput(int o, bool on) {
        if (o < 0 || o >= outs || (off.count(o) == 0) == on) return;
        if (on) off.erase(o);
        else off.insert(o);
        changed();
    }

    void setMute(bool on) {
        if (on == mute) return;
        mute = on;
        changed();
    }

    float autoWidth() const { return std::min(2000.0f, kLabelW + kPad + kCell * static_cast<float>(outs)); }
    float autoHeight() const {
        return std::min(2000.0f, kHeadH + 2.0f + kPad + kCell * static_cast<float>(std::max<size_t>(1, rows.size())));
    }

    void sizeTo(float w, float h) {
        setSize(w, h);
        expected_w = width();
        expected_h = height();
    }

    void onResized(int w, int h) {
        if (w == expected_w && h == expected_h) return;             // our own size, echoed back
        expected_w = w;
        expected_h = h;
        user_sized = true;
        repaint(gramsci::LAYER_ALL);
    }

    // --------------------------------------------------------------- messages
    void onBang(int) {
        for (int r = 0; r < static_cast<int>(rows.size()); ++r)
            for (int o = 0; o < outs; ++o)
                if (connected(r, o)) report(r, o, true);
    }

    void onList(int, int argc, t_atom* argv) {                       // <in> <out> <0|1>
        if (argc < 2) return;
        const float state = argc >= 3 ? atom_getfloat(&argv[2]) : 1.0f;
        setCell(clampi(atom_getfloat(&argv[0]), -1, kMax), clampi(atom_getfloat(&argv[1]), -1, kMax), state != 0.0f);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "set") onList(0, argc, argv);
        else if (sel == "row") {                         // saved state: inlet, signal channel, outputs
            if (argc < 2) return;
            const Row row{clampi(num(0, 0.0f), 0, kMax - 1), clampi(num(1, 0.0f), 0, kMax - 1)};
            std::set<int> list;
            for (int i = 2; i < argc; ++i) {
                const int o = clampi(num(i, -1.0f), -1, kMax);
                if (o >= 0) list.insert(o);
            }
            edited[row] = list;
            changed();
        }
        else if (sel == "output") { if (argc >= 1) setOutput(clampi(num(0, -1.0f), -1, kMax), num(1, 1.0f) != 0.0f); }
        else if (sel == "clear") {
            for (const Row& row : rows) edited[row] = {};
            changed();
        }
        else if (sel == "reset") {
            edited.clear();
            off.clear();
            changed();
        }
        else if (!setParam(sel, argc, argv))
            pd_error(&hdr.pd, "[gr.patchbay~] unknown message: %s", sel.c_str());
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        if (sel == "mute") setMute(num(1.0f) != 0.0f);
        else if (sel == "fadein") fadein_ms = clampMs(num(10.0f));
        else if (sel == "fadeout") fadeout_ms = clampMs(num(10.0f));
        else if (sel == "fade" || sel == "ramp") fadein_ms = fadeout_ms = clampMs(num(10.0f));
        else if (sel == "dark") { setTheme(num(1.0f) != 0.0f); clearThemeName(); }
        else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Matrix");
        b.addFloat("Fade in (ms)", "fadein", fadein_ms, 0.0f, 60000.0f);
        b.addFloat("Fade out (ms)", "fadeout", fadeout_ms, 0.0f, 60000.0f);
        b.addBool("Mute", "mute", mute);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }

    // the connections, saved with the patch when "keep" is on
    void saveState(StateWriter& w) {
        w.msg("reset");
        for (const auto& [row, list] : edited) {
            Atoms a{static_cast<float>(row.first), static_cast<float>(row.second)};
            for (const int o : list) a.f(static_cast<float>(o));
            w.msg("row", a);
        }
        for (const int o : off) w.msg("output", Atoms{static_cast<float>(o), 0.0f});
    }
    void savePreset(StateWriter& w) {
        saveState(w);
        w.msg("mute", {mute ? 1.0f : 0.0f});
    }
    void presetOutput() {                      // every cross point of the present rows
        for (int r = 0; r < static_cast<int>(rows.size()); ++r)
            for (int o = 0; o < outs; ++o) report(r, o, connected(r, o));
    }

private:
    // clamped as a float: converting an out-of-range value to int is undefined
    static int clampi(float v, int lo, int hi) {
        if (!(v > static_cast<float>(lo))) return lo;
        return v >= static_cast<float>(hi) ? hi : static_cast<int>(v);
    }

    static float clampMs(float v) { return v > 0.0f ? std::min(v, 60000.0f) : 0.0f; }

    int ctrlOutlet() const { return hdr.sigoutlets; }

    // draws the fades while they run, and follows a change in the number of rows
    static void onGuiTick(GrPatchbay* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->user_sized && (self->width() != static_cast<int>(self->autoWidth()) ||
                                  self->height() != static_cast<int>(self->autoHeight()))) {
            self->sizeTo(self->autoWidth(), self->autoHeight());
            self->repaint(gramsci::LAYER_ALL);
        }
        const bool ran = self->blocks != self->seen_blocks;
        self->seen_blocks = self->blocks;
        const bool now = ran && self->fading > 0;
        if (ran != self->running) self->repaint(gramsci::LAYER_ALL);
        self->running = ran;
        if (now || self->was_fading) self->repaint(gramsci::LAYER_ALL);
        self->was_fading = now;
        clock_delay(self->gui_clock, 33.0);
    }
};

extern "C" void setup_gr0x2epatchbay_tilde(void) {
    GrPatchbay::registerClass("gr.patchbay~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2epatchbay0x7e(void) { setup_gr0x2epatchbay_tilde(); }
