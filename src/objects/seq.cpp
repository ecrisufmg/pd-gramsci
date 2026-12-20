/**
 * @file seq.cpp
 * @brief Modern step sequencer grid with playback cursor for Pure Data and PlugData
 *
 * Supports:
 *  - Configurable grid of tracks/rows and steps/columns (@rows N, @steps N, default 8x16)
 *  - Real-time animated vertical playback cursor
 *  - Beat grouping markers (every 4 steps)
 *  - Mouse click and drag to paint / toggle triggers
 *  - Pattern editing: set, clear, random
 *  - Dual output: active row indices (list) and current step index (float)
 *  - Resizable with responsive pad geometry
 *  - Themes (gr_theme.h): @theme and [theme name(
 *  - Gaps between groups of steps and of rows (@groupx, @groupy, @groupgapx, @groupgapy, or explicit
 *    [breakcols( / [breakrows( lists), to set voices and macro time units apart
 *  - Colors per cell, row and column for active and empty pads ([rowcolorons(, [colcoloroffs(, ...)
 *  - Optional internal clock with independent voices (@mode row): every row plays left to right
 *    with its own tempo, length, direction and beat pattern (polymetry),
 *    in the manner of mtxstep; the cells that are hit go out of outlet 3 as [cellon row step 1(
 *  - Free voices (@mode paths): any number of playheads that move over the grid by steps of direction (a cyclic
 *    pattern of row and column moves, wrapping around at the borders), each with its own highlight color, and a
 *    ratio and phase against one master clock; a cycle of N beats lets a voice
 *    come in or go out only at the start of the next cycle, and a muted voice keeps running without sending cells
 *  - Microtiming on top of that clock, in percent of the step of each voice (or in milliseconds, [microunit ms(): a
 *    cyclic pattern for all voices, one for each voice, and a random "humanize" amount; the grid of the clock
 *    itself never drifts
 */

#include "gramsci.hpp"
#include "gr_cellcolors.h"
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>

class PxSeq : public gramsci::Object<PxSeq> {
public:
    int num_rows = 8;
    int num_steps = 16;
    int current_step = -1; // -1 = stopped/idle

    // grid[row][step] (row 0 = top)
    std::vector<std::vector<uint8_t>> grid;

    // spacing: the gap between neighbours, and the extra space at group breaks (before the step or row)
    float gap_x = 2.0f, gap_y = 2.0f;
    float group_gap_x = 6.0f, group_gap_y = 6.0f;
    int group_x = 0, group_y = 0;                       // regular groups of N steps / rows; 0 = none or explicit
    std::vector<uint8_t> col_break, row_break;          // 1 = extra space before this step / row
    ColorOverrides on_colors, off_colors;               // per cell, row and column, for active and empty pads
    ColorOverrides on_inactive, off_inactive;           // the same for a voice that is switched off (rows and columns only)

    // ---- independent voices: a row plays along the steps
    enum class Mode { Sync, Rows, Paths };
    struct Voice {
        bool on = true;                     // [sw row N 0( switches one voice off
        int pos = -1;                       // where the voice is along its axis; -1 = before the first tick
        int len = 0;                        // loop length; 0 = the whole axis
        double step_ms = 125.0;             // time of one tick
        double delay_ms = 0.0;              // wait before the first tick after start
        std::vector<int> dirpat{1};         // how far each tick moves, cycled (negative = backwards)
        std::vector<float> beatpat{1.0f};   // duration of each tick in steps, cycled
        size_t dir_i = 0, beat_i = 0;
        double due = 0.0;                   // logical time of the next tick
        int jump = -1;                      // [num( waits here for the next tick
        int shown = -1;                     // the position that has been sent last (what the pads show)
        std::vector<float> micro;           // displacement in ms by position along the axis, cycled; added to the general one
        float humanize = 0.0f;              // random displacement of up to +-ms, added to the general one
    };
    // a free voice: a playhead that moves over the grid by a cyclic pattern of moves, locked to the master clock
    struct PathVoice {
        int r = 0, c = 0;                   // where it is
        int sr = 0, sc = 0;                 // where it starts (and starts again after a restart)
        bool started = false;
        int shown_r = -1, shown_c = -1;     // the cell that has been sent last (what the pads show)
        int trail = -1;                     // cells it leaves fading behind it (-1: the general value, 0: none)
        std::vector<std::pair<int, int>> hist;   // the cells it showed before, the newest last
        std::vector<std::pair<int, int>> moves{{0, 1}};   // (rows, steps) of each tick, cycled; (0, 0) repeats the cell
        size_t mi = 0;
        long count = 0;                     // ticks so far (indexes the microtiming pattern)
        int wrap = 0;                       // at a border: 0 = jump to the opposite side, 1 = carry on to the next line
        bool on = true;
        bool muted = false;                 // keeps running (and showing) without sending cells
        int pend = 0;                       // waits for the next cycle: 1 to come in, 2 to go out
        double ratio = 1.0;                 // master ticks per step of this voice
        double phase = 0.0;                 // master ticks to wait at the start
        double due = 0.0;
        int jump_r = -1, jump_c = -1;       // [pathpos( while running: lands here on its next tick
        bool has_color = false;
        gramsci::Color color;
        std::vector<float> micro;
        float humanize = 0.0f;
    };
    // a cell that has been reached and is waiting for its (displaced) moment to go out
    struct Out {
        double t = 0.0;
        int r = 0, s = 0, idx = 0, pos = 0;
        bool lit = false;
        int kind = 0;                       // 0 row voice, 2 free voice
    };
    Mode mode = Mode::Sync;
    bool running = false;
    bool emit_off = false;                  // also send [celloff( for empty cells
    float inactive_alpha = 0.45f;           // how much of a switched-off voice stays visible
    double bpm = 120.0;
    int divisions = 4;                      // steps per beat
    std::vector<Voice> row_voice;
    std::vector<PathVoice> paths;
    long mtick = 0;                         // master ticks counted for an outside clock (bang) in paths mode
    int cycle_beats = 0;                    // length of the cycle in beats of the master clock; 0 = no cycle
    long mk = 0;                            // master ticks done by the internal clock
    double master_due = 0.0;                // logical time of the next master tick
    std::vector<Out> outq;                  // sorted by time
    std::vector<float> micro_pat;           // general microtiming pattern (ms by position, cycled)
    float micro_amt = 1.0f;                 // scales the patterns (not the humanize amount)
    int trail_g = 0;                        // general length of the trail of the free voices
    bool micro_pct = true;                  // the micro values are percent of the step of the voice (false: milliseconds)
    float humanize_g = 0.0f;                // general random displacement (+-ms)
    double lead_ticks = 0.0;                // voices are computed this much before their time, so that early cells fit
    static constexpr float kMaxMicro = 200.0f;
    t_clock* clk = nullptr;
    double ticks_per_ms = 14112.0;          // Pd logical time units in one millisecond

    ~PxSeq() {
        if (clk) clock_free(clk);
    }

    static double tempoMs(double b, int d) { return 60000.0 / (std::max(b, 0.001) * static_cast<double>(std::max(d, 1))); }
    bool rowsOn() const { return mode == Mode::Rows; }
    int axisLen(bool row) const { return row ? num_steps : num_rows; }
    int loopLen(const Voice& v, bool row) const {
        const int a = axisLen(row);
        return v.len > 0 ? std::min(v.len, a) : a;
    }
    static const char* modeName(Mode m) {
        switch (m) {
            case Mode::Rows: return "row";
            case Mode::Paths: return "paths";
            default: return "sync";
        }
    }
    static bool parseMode(const t_atom& a, Mode& out) {
        if (a.a_type == A_SYMBOL && a.a_w.w_symbol) {
            const std::string s = a.a_w.w_symbol->s_name;
            if (s == "sync" || s == "off" || s == "none") out = Mode::Sync;
            else if (s == "row" || s == "rows") out = Mode::Rows;
            else if (s == "paths" || s == "path" || s == "voices") out = Mode::Paths;
            else return false;
            return true;
        }
        const int i = static_cast<int>(atom_getfloat(const_cast<t_atom*>(&a)));
        if (i < 0 || i > 2) return false;
        out = static_cast<Mode>(i);
        return true;
    }

    // Displacement in ms of the cell at position pos of a voice
    float microScale(double step_ms) const { return micro_pct ? static_cast<float>(step_ms / 100.0) : 1.0f; }
    float microMs(const Voice& v, int pos) { return microMsOf(v.micro, v.humanize, pos, v.step_ms); }
    float microMsOf(const std::vector<float>& vm, float vh, int pos, double step_ms) {
        float m = 0.0f;
        if (!micro_pat.empty()) m += micro_pat[static_cast<size_t>(pos) % micro_pat.size()] * micro_amt;
        if (!vm.empty()) m += vm[static_cast<size_t>(pos) % vm.size()] * micro_amt;
        const float h = std::max(0.0f, humanize_g) + std::max(0.0f, vh);
        if (h > 0.0f) m += std::uniform_real_distribution<float>(-h, h)(rng);
        return std::clamp(m * microScale(step_ms), -kMaxMicro, kMaxMicro);
    }
    // The fixed part of the displacement (no random), for drawing
    float microFixed(const Voice& v, int pos) const {
        const float scale = microScale(v.step_ms);
        float m = 0.0f;
        if (!micro_pat.empty()) m += micro_pat[static_cast<size_t>(pos) % micro_pat.size()] * micro_amt;
        if (!v.micro.empty()) m += v.micro[static_cast<size_t>(pos) % v.micro.size()] * micro_amt;
        return m * scale;
    }
    void updateLead() {
        bool any = !micro_pat.empty() || humanize_g > 0.0f;
        for (const auto& v : row_voice) any = any || !v.micro.empty() || v.humanize > 0.0f;
        for (const auto& v : paths) any = any || !v.micro.empty() || v.humanize > 0.0f;
        lead_ticks = any ? static_cast<double>(kMaxMicro) * ticks_per_ms : 0.0;
    }

    void resizeVoices() {
        const double ms = tempoMs(bpm, divisions);
        const size_t r = static_cast<size_t>(num_rows);
        if (row_voice.size() < r) { Voice v; v.step_ms = ms; row_voice.resize(r, v); }
        row_voice.resize(r);
        for (auto& v : row_voice) if (v.pos >= num_steps) v.pos = -1;
        on_inactive.resize(num_rows, num_steps);
        off_inactive.resize(num_rows, num_steps);
    }

    int drag_paint_val = 1; // 1 = activate, 0 = deactivate during drag
    bool dark = true;
    std::mt19937 rng{std::random_device{}()};

    gramsci::Color c_pad_off;
    gramsci::Color c_pad_on;
    gramsci::Color c_pad_border;
    gramsci::Color c_cursor;
    gramsci::Color c_beat_marker;
    gramsci::Color c_bg;        // behind the pads
    gramsci::Color c_flash;     // mixed into the active pads under the cursor

    void onTheme(const gramsci::theme::Theme& t) {
        dark          = t.dark();
        c_bg          = t.surface;
        c_pad_off     = t.well;
        c_pad_on      = t.accent;
        c_pad_border  = t.border;
        // the cursor has to stand out from the active pads: some themes use the accent as the play color
        const bool same = t.play.r == t.accent.r && t.play.g == t.accent.g && t.play.b == t.accent.b;
        c_cursor      = same ? t.text : t.play;
        c_beat_marker = t.text.withAlpha(0.12f);
        c_flash       = t.dark() ? t.text : t.surface;      // always lightens the pad
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        c_pad_off     = Color::fromHSB(0.0f, 0.0f, dark ? 0.18f : 0.88f);
        c_pad_on      = Color::fromHSB(0.58f, dark ? 0.70f : 0.75f, dark ? 0.90f : 0.65f);
        c_pad_border  = Color::fromHSB(0.0f, 0.0f, dark ? 0.28f : 0.75f);
        c_cursor      = Color::fromHSB(dark ? 0.12f : 0.08f, 0.85f, dark ? 0.95f : 0.90f); // warm amber
        c_beat_marker = dark ? Color(255, 255, 255, 25) : Color(0, 0, 0, 20);
        c_bg          = Color(0, 0, 0, 60);
        c_flash       = Color(255, 255, 255, 255);
    }

    // Changes the grid size keeping the cells that still fit
    void resizeGrid(int rows, int steps) {
        num_rows = std::clamp(rows, 1, 64);
        num_steps = std::clamp(steps, 1, 128);
        grid.resize(static_cast<size_t>(num_rows));
        for (auto& r : grid) r.resize(static_cast<size_t>(num_steps), 0);
        if (current_step >= num_steps) current_step = -1;
        col_break.resize(static_cast<size_t>(num_steps), 0);
        row_break.resize(static_cast<size_t>(num_rows), 0);
        if (group_x > 0) applyGroups(true);
        if (group_y > 0) applyGroups(false);
        on_colors.resize(num_rows, num_steps);
        off_colors.resize(num_rows, num_steps);
        resizeVoices();
    }

    // Regular groups: a break before every N-th step (columns) or row
    void applyGroups(bool columns) {
        auto& br = columns ? col_break : row_break;
        const int n = columns ? group_x : group_y;
        for (size_t i = 0; i < br.size(); ++i) br[i] = (n > 0 && i > 0 && static_cast<int>(i) % n == 0) ? 1 : 0;
    }
    static int breaksBefore(const std::vector<uint8_t>& br, int i) {
        int n = 0;
        for (int k = 1; k <= i && k < static_cast<int>(br.size()); ++k) n += br[static_cast<size_t>(k)] ? 1 : 0;
        return n;
    }

    void setup(const gramsci::ArgParser& parser) {
        num_rows = std::clamp(static_cast<int>(parser.getFloat("rows r", 8.0f)), 1, 64);
        num_steps = std::clamp(static_cast<int>(parser.getFloat("steps s", 16.0f)), 1, 128);

        initGrid();
        col_break.assign(static_cast<size_t>(num_steps), 0);
        row_break.assign(static_cast<size_t>(num_rows), 0);
        on_colors.resize(num_rows, num_steps);
        off_colors.resize(num_rows, num_steps);
        const float g = std::clamp(parser.getFloat("gap", 2.0f), 0.0f, 50.0f);
        gap_x = std::clamp(parser.getFloat("gapx", g), 0.0f, 50.0f);
        gap_y = std::clamp(parser.getFloat("gapy", g), 0.0f, 50.0f);
        group_gap_x = std::clamp(parser.getFloat("groupgapx", 6.0f), 0.0f, 100.0f);
        group_gap_y = std::clamp(parser.getFloat("groupgapy", 6.0f), 0.0f, 100.0f);
        group_x = std::clamp(static_cast<int>(parser.getFloat("groupx", 0.0f)), 0, 128);
        group_y = std::clamp(static_cast<int>(parser.getFloat("groupy", 0.0f)), 0, 64);
        applyGroups(true);
        applyGroups(false);

        bpm = std::clamp(static_cast<double>(parser.getFloat("bpm", 120.0f)), 1.0, 999.0);
        divisions = std::clamp(static_cast<int>(parser.getFloat("div", 4.0f)), 1, 64);
        emit_off = parser.getBool("emitoff", false);
        inactive_alpha = std::clamp(parser.getFloat("inactivealpha", 0.45f), 0.0f, 1.0f);
        {
            const std::string m = parser.getString("mode", "sync");
            t_atom a;
            SETSYMBOL(&a, gensym(m.c_str()));
            if (!parseMode(a, mode)) mode = Mode::Sync;
        }
        resizeVoices();

        float defW = std::max(180.0f, static_cast<float>(num_steps) * 16.0f + 16.0f);
        float defH = std::max(100.0f, static_cast<float>(num_rows) * 14.0f + 16.0f);
        float w = parser.getFloat("width w", defW);
        float h = parser.getFloat("height h", defH);
        setSize(w, h);
        setResizable(true, 80, 50, false);

        setTheme(parser.getBool("dark", true));
        useTheme(parser);
        c_pad_off     = colorArg(parser, "padoff bg", c_pad_off);
        c_pad_on      = colorArg(parser, "accent padon", c_pad_on);
        c_pad_border  = colorArg(parser, "border", c_pad_border);
        c_cursor      = colorArg(parser, "cursor", c_cursor);
        const uint8_t beat_alpha = c_beat_marker.a;     // the beat shading stays translucent
        c_beat_marker = colorArg(parser, "beat", c_beat_marker);
        c_beat_marker.a = beat_alpha;

        createInlets(1);
        // 0: list of active row indices, 1: current step float, 2: list of all row states (0/1)   (mode sync)
        // 3: [cellon row step 1( for every cell the voices hit (and [celloff( with @emitoff 1)       (modes row and paths)
        createOutlets(4);        // the cell messages end with the voice that played them
        clk = clock_new(this, reinterpret_cast<t_method>(&PxSeq::onTick));
        {
            const double t0 = clock_getlogicaltime();
            ticks_per_ms = (clock_getsystimeafter(1000.0) - t0) / 1000.0;
            if (!(ticks_per_ms > 1.0)) ticks_per_ms = 14112.0;
        }
        updateLead();
        if (parser.getBool("run", false)) startClock();
    }

    // ------------------------------------------------------------------ voices and their clock

    // One tick of one voice: moves it along its axis and sends the cell it lands on
    // immediate: a tick that was asked for from outside (bang, numnow); it goes out at once, without microtiming
    void tickVoice(bool row, int idx, Voice& v, bool immediate = false) {
        const double nominal = v.due;
        const int L = std::max(1, loopLen(v, row));
        const int inc = v.dirpat[v.dir_i % v.dirpat.size()];
        if (v.jump >= 0) {
            v.pos = std::clamp(v.jump, 0, L - 1);
            v.jump = -1;
        } else if (v.pos < 0) {                       // the first tick only puts the voice at its start
            v.pos = inc >= 0 ? 0 : L - 1;
        } else {
            v.pos = ((v.pos + inc) % L + L) % L;
            ++v.dir_i;
        }
        const float mult = std::max(0.01f, v.beatpat[v.beat_i % v.beatpat.size()]);
        ++v.beat_i;
        v.due += v.step_ms * static_cast<double>(mult) * ticks_per_ms;
        const int r = row ? idx : v.pos;
        const int s = row ? v.pos : idx;
        Out o;
        o.r = r; o.s = s; o.idx = idx; o.pos = v.pos; o.kind = row ? 0 : 1;
        o.lit = grid[static_cast<size_t>(r)][static_cast<size_t>(s)] > 0;
        if (immediate) {
            emitOut(o);
            return;
        }
        // the displacement only moves this cell: the next tick is still counted from the clock grid
        const double now = clock_getlogicaltime();
        o.t = std::max(now, nominal + static_cast<double>(microMs(v, v.pos)) * ticks_per_ms);
        const auto at = std::upper_bound(outq.begin(), outq.end(), o, [](const Out& a, const Out& b) { return a.t < b.t; });
        outq.insert(at, o);
    }

    void emitOut(const Out& o) {
        if (o.kind == 2) {
            if (o.idx >= 0 && o.idx < static_cast<int>(paths.size())) {
                PathVoice& pv = paths[static_cast<size_t>(o.idx)];
                if (pv.shown_r >= 0 && (pv.shown_r != o.r || pv.shown_c != o.s)) {
                    pv.hist.emplace_back(pv.shown_r, pv.shown_c);
                    if (pv.hist.size() > 64) pv.hist.erase(pv.hist.begin());
                }
                pv.shown_r = o.r;
                pv.shown_c = o.s;
                if (pv.muted) return;
            }
        } else {
            auto& vv = row_voice;
            if (o.idx >= 0 && o.idx < static_cast<int>(vv.size())) vv[static_cast<size_t>(o.idx)].shown = o.pos;
        }
        if (o.r < 0 || o.s < 0 || o.r >= num_rows || o.s >= num_steps) return;
        if (o.lit || emit_off) {
            t_atom a[4];
            SETFLOAT(&a[0], static_cast<float>(o.r));
            SETFLOAT(&a[1], static_cast<float>(o.s));
            SETFLOAT(&a[2], o.lit ? 1.0f : 0.0f);
            SETFLOAT(&a[3], static_cast<float>(o.idx));          // which voice: its row, or its number
            outletAnything(3, gensym(o.lit ? "cellon" : "celloff"), 4, a);
        }
    }

    // ---- free voices
    double masterMs() const { return tempoMs(bpm, divisions); }
    gramsci::Color pathColor(size_t i) const {
        if (paths[i].has_color) return paths[i].color;
        return gramsci::Color::fromHSB(std::fmod(0.06f + 0.382f * static_cast<float>(i), 1.0f), 0.75f, 0.95f);
    }
    void setPathCount(int n) {
        n = std::clamp(n, 0, 64);
        const size_t old = paths.size();
        paths.resize(static_cast<size_t>(n));
        for (size_t i = old; i < paths.size(); ++i) paths[i].sr = paths[i].r = static_cast<int>(i) % std::max(1, num_rows);
        updateLead();
    }
    long cycleTicks() const { return static_cast<long>(cycle_beats) * std::max(1, divisions); }
    // The start of a cycle: voices that were waiting come in or go out, and the cycle is announced
    // t = logical time of the master tick (internal clock); for an outside clock the voices simply start counting here
    void cycleBoundary(long k, double t, bool clocked) {
        const long ct = cycleTicks();
        if (ct <= 0 || k % ct != 0) return;
        for (auto& pv : paths) {
            if (pv.pend == 1) {
                pv.on = true;
                restartPath(pv);
                if (clocked) pv.due = t + pv.phase * masterMs() * ticks_per_ms;
            } else if (pv.pend == 2) {
                pv.on = false;
            }
            pv.pend = 0;
        }
        t_atom a[1];
        SETFLOAT(&a[0], static_cast<float>(k / ct));
        outletAnything(3, gensym("cycle"), 1, a);
    }
    // The master clock of the internal engine: one tick per step of the master tempo
    void masterTick() {
        const long k = mk++;
        const double t = master_due;
        master_due += masterMs() * ticks_per_ms;
        cycleBoundary(k, t, true);
    }

    static int fdiv(int a, int b) { return (a - (((a % b) + b) % b)) / b; }
    static int fmod_(int a, int b) { return ((a % b) + b) % b; }
    static void restartPath(PathVoice& p) {
        p.started = false;
        p.mi = 0;
        p.count = 0;
        p.shown_r = p.shown_c = -1;
        p.hist.clear();
        p.jump_r = p.jump_c = -1;
    }
    // Moves a voice by (dr, dc) cells; at a border it jumps to the opposite side or carries on to the next line
    void movePath(PathVoice& p, int dr, int dc) const {
        const int R = std::max(1, num_rows), S = std::max(1, num_steps);
        if (p.wrap == 0) {
            p.r = fmod_(p.r + dr, R);
            p.c = fmod_(p.c + dc, S);
        } else {
            int nc = p.c + dc;
            const int cr = fdiv(nc, S);
            nc = fmod_(nc, S);
            int nr = p.r + dr + cr;
            const int cc = fdiv(nr, R);
            nr = fmod_(nr, R);
            p.r = nr;
            p.c = fmod_(nc + cc, S);
        }
    }
    // One tick of a free voice: it moves and sends the cell it lands on
    void tickPath(int i, bool immediate = false) {
        PathVoice& p = paths[static_cast<size_t>(i)];
        const double nominal = p.due;
        p.due += masterMs() * std::max(0.05, p.ratio) * ticks_per_ms;
        const int R = std::max(1, num_rows), S = std::max(1, num_steps);
        if (p.jump_r >= 0) {
            p.r = std::clamp(p.jump_r, 0, R - 1);
            p.c = std::clamp(p.jump_c, 0, S - 1);
            p.jump_r = p.jump_c = -1;
            p.started = true;
        } else if (!p.started) {                     // the first tick only puts the voice at its start
            p.r = std::clamp(p.sr, 0, R - 1);
            p.c = std::clamp(p.sc, 0, S - 1);
            p.started = true;
        } else {
            const auto mv = p.moves[p.mi % p.moves.size()];
            ++p.mi;
            movePath(p, mv.first, mv.second);
        }
        const long idx = p.count++;
        Out o;
        o.kind = 2; o.idx = i; o.r = p.r; o.s = p.c;
        o.lit = grid[static_cast<size_t>(o.r)][static_cast<size_t>(o.s)] > 0;
        if (immediate) { emitOut(o); return; }
        const double now = clock_getlogicaltime();
        o.t = std::max(now, nominal + static_cast<double>(microMsOf(p.micro, p.humanize, static_cast<int>(idx % 100000), masterMs() * std::max(0.05, p.ratio))) * ticks_per_ms);
        const auto at = std::upper_bound(outq.begin(), outq.end(), o, [](const Out& a, const Out& b) { return a.t < b.t; });
        outq.insert(at, o);
    }

    // [paths <n>], [pathpos <v> <row> <step>], [pathxy <v> <dx> <dy> ...] (x to the right, y upwards), [pathdiv <v> <ratio>], ...
    // false if it is not one of them
    bool pathMessage(const std::string& sel, int argc, t_atom* argv) {
        if (sel.compare(0, 4, "path") != 0) return false;
        auto num = [&](int k) { return atom_getfloat(&argv[k]); };
        if (sel == "paths") {
            if (argc >= 1) setPathCount(static_cast<int>(num(0)));
            return true;
        }
        if (sel == "pathcycle") {                               // [pathcycle <beats>]: 0 = no cycle
            if (argc >= 1) cycle_beats = std::clamp(static_cast<int>(num(0)), 0, 256);
            return true;
        }
        static const char* const known[] = {"pathpos", "pathxy", "pathwrap", "pathdiv", "pathphase", "pathsw", "pathcolor",
                                            "pathmicro", "pathhumanize", "pathmute", "pathin", "pathout", "pathtrail"};
        bool ok = false;
        for (const char* k : known) ok = ok || sel == k;
        if (!ok) return false;
        if (argc < 1) return true;
        const int v = static_cast<int>(num(0));
        if (v < 0 || v >= 64) return true;
        if (v >= static_cast<int>(paths.size())) setPathCount(v + 1);
        PathVoice& p = paths[static_cast<size_t>(v)];
        const int n = argc - 1;
        if (sel == "pathpos") {                                 // where it starts, and where it lands on its next tick
            if (n >= 2) {
                p.sr = std::clamp(static_cast<int>(num(1)), 0, std::max(0, num_rows - 1));
                p.sc = std::clamp(static_cast<int>(num(2)), 0, std::max(0, num_steps - 1));
                p.jump_r = p.sr;
                p.jump_c = p.sc;
            }
        } else if (sel == "pathxy") {                 // pairs (x, y): 1 0 right, -1 0 left, 0 1 up, 0 -1 down; stored as (rows, steps)
            p.moves.clear();
            for (int k = 1; k + 1 < argc && p.moves.size() < 1024; k += 2)
                p.moves.push_back({-static_cast<int>(num(k + 1)), static_cast<int>(num(k))});
            if (p.moves.empty()) p.moves.push_back({0, 1});
            p.mi = 0;
        } else if (sel == "pathwrap") {
            if (n >= 1) p.wrap = num(1) != 0.0f ? 1 : 0;
        } else if (sel == "pathdiv") {
            if (n >= 1) p.ratio = std::clamp(static_cast<double>(num(1)), 0.05, 64.0);
        } else if (sel == "pathphase") {
            if (n >= 1) p.phase = std::max(0.0, static_cast<double>(num(1)));
        } else if (sel == "pathsw") {
            if (n >= 1) p.on = num(1) != 0.0f;
            if (running) rearmClock();
        } else if (sel == "pathcolor") {
            if (n >= 1 && argv[1].a_type == A_SYMBOL && argv[1].a_w.w_symbol && std::string(argv[1].a_w.w_symbol->s_name) == "none") {
                p.has_color = false;
            } else if (n >= 1) {
                p.color = readCellColor(n, argv + 1, pathColor(static_cast<size_t>(v)));
                p.has_color = true;
            }
        } else if (sel == "pathmicro") {
            p.micro.clear();
            for (int k = 1; k < argc; ++k) p.micro.push_back(std::clamp(num(k), -kMaxMicro, kMaxMicro));
            updateLead();
        } else if (sel == "pathhumanize") {
            p.humanize = n >= 1 ? std::clamp(num(1), 0.0f, kMaxMicro) : 0.0f;
            updateLead();
        } else if (sel == "pathtrail") {                 // cells that fade behind a voice (-1: the general value)
            if (n >= 1) p.trail = std::clamp(static_cast<int>(num(1)), -1, 64);
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "pathmute") {
            p.muted = n < 1 || num(1) != 0.0f;
        } else if (sel == "pathin" || sel == "pathout") {
            const bool in = (sel == "pathin");
            if (cycleTicks() <= 0 || !running) {                // no cycle to wait for: at once
                if (in && !p.on) { p.on = true; restartPath(p); p.due = clock_getlogicaltime() + p.phase * masterMs() * ticks_per_ms; }
                if (!in) p.on = false;
                p.pend = 0;
            } else if (in) {
                p.pend = p.on ? 0 : 1;                           // already running: only cancel a stop that was waiting
            } else {
                p.pend = p.on ? 2 : 0;
            }
            if (running) rearmClock();
        }
        return true;
    }

    template <class F>
    void eachActiveVoice(F fn) {
        if (rowsOn())
            for (int i = 0; i < num_rows; ++i) if (row_voice[static_cast<size_t>(i)].on) fn(true, i, row_voice[static_cast<size_t>(i)]);
    }

    void rearmClock() {
        if (!clk) return;
        double next = 0.0;
        bool any = false;
        if (running && mode != Mode::Sync)
            eachActiveVoice([&](bool, int, Voice& v) {
                if (!any || v.due - lead_ticks < next) { next = v.due - lead_ticks; any = true; }
            });
        if (running && mode == Mode::Paths) {
            for (const auto& p : paths)
                if (p.on && (!any || p.due - lead_ticks < next)) { next = p.due - lead_ticks; any = true; }
            if (cycleTicks() > 0 && (!any || master_due - lead_ticks < next)) { next = master_due - lead_ticks; any = true; }
        }
        if (!outq.empty() && (!any || outq.front().t < next)) { next = outq.front().t; any = true; }
        if (any) clock_set(clk, next);
        else clock_unset(clk);
    }

    void startClock() {
        if (mode == Mode::Sync) return;
        running = true;
        const double now = clock_getlogicaltime();
        eachActiveVoice([&](bool, int, Voice& v) { v.due = now + v.delay_ms * ticks_per_ms; });
        if (mode == Mode::Paths) {
            mk = 0;
            master_due = now;
            for (auto& p : paths) { p.pend = 0; p.due = now + p.phase * masterMs() * ticks_per_ms; }   // all voices count from the same start
        }
        rearmClock();
        repaint(gramsci::LAYER_MAIN);
    }

    void stopClock() {
        running = false;
        outq.clear();
        if (clk) clock_unset(clk);
        repaint(gramsci::LAYER_MAIN);
    }

    void resetVoices() {
        outq.clear();
        for (auto& v : row_voice) { v.pos = v.shown = -1; v.dir_i = v.beat_i = 0; v.jump = -1; }
        for (auto& v : paths) { restartPath(v); v.pend = 0; }
        mtick = 0;
        mk = 0;
        if (running) startClock();
    }

    // What is due, in order of time: voices that reach their next cell (a little before its time when
    // microtiming is on) and cells that have waited for their displaced moment; the clock is then set to the next one
    static void onTick(PxSeq* x) {
        gramsci::StateLock lk(x->stateMutex());
        const double now = clock_getlogicaltime();
        const double too_late = 1000.0 * x->ticks_per_ms;
        for (int guard = 0; guard < 200000; ++guard) {
            Voice* best = nullptr;
            bool best_row = false;
            int best_idx = -1;
            int best_path = -1;
            if (x->running) {
                x->eachActiveVoice([&](bool row, int i, Voice& v) {
                    if (!best || v.due < best->due) { best = &v; best_row = row; best_idx = i; }
                });
                if (x->mode == Mode::Paths)
                    for (int i = 0; i < static_cast<int>(x->paths.size()); ++i) {
                        const PathVoice& p = x->paths[static_cast<size_t>(i)];
                        if (!p.on) continue;
                        if ((!best && best_path < 0) || (best_path >= 0 ? p.due < x->paths[static_cast<size_t>(best_path)].due : p.due < best->due))
                            { best_path = i; best = nullptr; }
                    }
            }
            double due = 0.0;
            if (best_path >= 0) due = x->paths[static_cast<size_t>(best_path)].due;
            else if (best) due = best->due;
            bool has_voice = best || best_path >= 0;
            // the master clock counts for the cycle: it goes first when it is due together with a voice
            if (x->running && x->mode == Mode::Paths && x->cycleTicks() > 0 && (!has_voice || x->master_due <= due)) {
                due = x->master_due;
                has_voice = true;
                best = nullptr;
                best_path = -2;
            }
            const bool voice_due = has_voice && due - x->lead_ticks <= now;
            const bool out_due = !x->outq.empty() && x->outq.front().t <= now;
            if (!voice_due && !out_due) break;
            if (out_due && (!voice_due || x->outq.front().t <= due - x->lead_ticks)) {
                const Out o = x->outq.front();
                x->outq.erase(x->outq.begin());
                x->emitOut(o);
                continue;
            }
            if (best_path == -2) {
                if (now - x->master_due > too_late) x->master_due = now + x->lead_ticks;
                x->masterTick();
            } else if (best_path >= 0) {
                PathVoice& p = x->paths[static_cast<size_t>(best_path)];
                if (now - p.due > too_late) p.due = now + x->lead_ticks;       // far behind (paused patch): do not burst
                x->tickPath(best_path);
            } else {
                if (now - best->due > too_late) best->due = now + x->lead_ticks;
                x->tickVoice(best_row, best_idx, *best);
            }
        }
        x->rearmClock();
        x->repaint(gramsci::LAYER_MAIN);
    }

    // Optional [row N( in front of the numbers of a message: how many atoms it took (0 = every voice)
    static int voiceTarget(int argc, t_atom* argv, bool& row, int& idx) {
        if (argc >= 2 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) {
            const std::string s = argv[0].a_w.w_symbol->s_name;
            if (s == "row") {
                row = true;
                idx = static_cast<int>(atom_getfloat(&argv[1]));
                return 2;
            }
        }
        return 0;
    }
    template <class F>
    void forVoices(int used, bool row, int idx, F fn) {
        if (used) {
            auto& vv = row_voice;
            if (idx >= 0 && idx < static_cast<int>(vv.size())) fn(vv[static_cast<size_t>(idx)], row, idx);
        } else {
            for (int i = 0; i < num_rows; ++i) fn(row_voice[static_cast<size_t>(i)], true, i);
        }
    }

    // The messages of the independent voices; shared by messages, the properties panel and the saved state
    bool voiceMessage(const std::string& sel, int argc, t_atom* argv) {
        if (pathMessage(sel, argc, argv)) return true;
        bool row = true;
        int idx = 0;
        const int used = voiceTarget(argc, argv, row, idx);
        const int n = argc - used;                                     // atoms after the target
        auto num = [&](int k) { return atom_getfloat(&argv[used + k]); };
        if (sel == "start") { startClock(); return true; }
        if (sel == "stop") { stopClock(); return true; }
        if (sel == "restart") { resetVoices(); startClock(); return true; }
        if (sel == "sw") {
            if (n < 1) return true;
            if (used) forVoices(used, row, idx, [&](Voice& v, bool, int) { v.on = num(0) != 0.0f; });
            else if (num(0) != 0.0f) startClock();
            else stopClock();
            if (running) rearmClock();
            return true;
        }
        if (sel == "bpm" || sel == "ms" || sel == "sec" || sel == "cps") {
            if (n < 1) return true;
            double ms = 0.0;
            int div = used ? 4 : divisions;
            if (sel == "bpm") {
                if (n >= 2) div = std::clamp(static_cast<int>(num(1)), 1, 64);
                ms = tempoMs(num(0), div);
            } else if (sel == "ms") ms = num(0);
            else if (sel == "sec") ms = num(0) * 1000.0;
            else ms = num(0) > 0.0f ? 1000.0 / static_cast<double>(num(0)) : 0.0;
            ms = std::clamp(ms, 1.0, 3600000.0);
            if (!used && sel == "bpm") { bpm = std::clamp(static_cast<double>(num(0)), 1.0, 999.0); divisions = div; }
            forVoices(used, row, idx, [&](Voice& v, bool, int) { v.step_ms = ms; });
            return true;
        }
        if (sel == "micro") {                           // ms by position along the voice, cycled; no number clears
            std::vector<float> pat;
            for (int k = 0; k < n; ++k) pat.push_back(std::clamp(num(k), -kMaxMicro, kMaxMicro));
            if (used) forVoices(used, row, idx, [&](Voice& v, bool, int) { v.micro = pat; });
            else micro_pat = pat;
            updateLead();
            return true;
        }
        if (sel == "humanize") {
            if (n < 1 && !used) { humanize_g = 0.0f; updateLead(); return true; }
            const float h = n < 1 ? 0.0f : std::clamp(num(0), 0.0f, kMaxMicro);
            if (used) forVoices(used, row, idx, [&](Voice& v, bool, int) { v.humanize = h; });
            else humanize_g = h;
            updateLead();
            return true;
        }
        if (sel == "microunit") {                       // percent of the step (default) or milliseconds
            if (n >= 1) {
                if (argv[used].a_type == A_SYMBOL && argv[used].a_w.w_symbol) {
                    const std::string s = argv[used].a_w.w_symbol->s_name;
                    micro_pct = !(s == "ms" || s == "milliseconds" || s == "abs" || s == "absolute");
                } else {
                    micro_pct = num(0) == 0.0f;
                }
            }
            return true;
        }
        if (sel == "microamt") {
            if (n >= 1) micro_amt = std::clamp(num(0), 0.0f, 4.0f);
            return true;
        }
        if (sel == "len") {
            if (n < 1) return true;
            forVoices(used, row, idx, [&](Voice& v, bool, int) { v.len = std::clamp(static_cast<int>(num(0)), 0, 128); });
            return true;
        }
        if (sel == "delay") {
            if (n < 1) return true;
            forVoices(used, row, idx, [&](Voice& v, bool, int) { v.delay_ms = std::clamp(static_cast<double>(num(0)), 0.0, 3600000.0); });
            return true;
        }
        if (sel == "dirpat") {
            std::vector<int> pat;
            for (int k = 0; k < n; ++k) pat.push_back(static_cast<int>(num(k)));
            if (pat.empty()) pat.push_back(1);
            forVoices(used, row, idx, [&](Voice& v, bool, int) { v.dirpat = pat; v.dir_i = 0; });
            return true;
        }
        if (sel == "beatpat") {
            std::vector<float> pat;
            for (int k = 0; k < n; ++k) pat.push_back(std::max(0.01f, num(k)));
            if (pat.empty()) pat.push_back(1.0f);
            forVoices(used, row, idx, [&](Voice& v, bool, int) { v.beatpat = pat; v.beat_i = 0; });
            return true;
        }
        if (sel == "num" || sel == "numnow") {          // jump: on the next tick, or at once (the cell is sent now)
            if (n < 1) return true;
            const int to = static_cast<int>(num(0));
            forVoices(used, row, idx, [&](Voice& v, bool r, int i) {
                v.jump = std::max(0, to);
                if (sel == "numnow" && rowsOn() && v.on) {
                    const double due = v.due;
                    tickVoice(r, i, v, true);
                    v.due = running ? clock_getlogicaltime() + v.step_ms * ticks_per_ms : due;
                }
            });
            if (running) rearmClock();
            return true;
        }
        return false;
    }

    // [mode sync|row|paths( (or 0..2)
    void setMode(int argc, t_atom* argv) {
        Mode m = mode;
        if (argc < 1 || !parseMode(argv[0], m)) return;
        mode = m;
        if (mode == Mode::Sync) stopClock();
        else if (running) startClock();
    }

    void initGrid() {
        grid.assign(static_cast<size_t>(num_rows), std::vector<uint8_t>(static_cast<size_t>(num_steps), 0));
    }

    void onResized(int, int) {
        repaint(gramsci::LAYER_MAIN);
    }

    void stepTo(int step, bool emit) {
        if (num_steps <= 0) return;
        current_step = ((step % num_steps) + num_steps) % num_steps;
        repaint(gramsci::LAYER_MAIN);

        if (emit) {
            // Outlet 2: column state list (0/1 for all rows)
            std::vector<t_atom> col_atoms(static_cast<size_t>(num_rows));
            std::vector<t_atom> active_rows;
            for (int r = 0; r < num_rows; ++r) {
                uint8_t val = grid[static_cast<size_t>(r)][static_cast<size_t>(current_step)];
                SETFLOAT(&col_atoms[static_cast<size_t>(r)], static_cast<float>(val));
                if (val > 0) {
                    t_atom a;
                    SETFLOAT(&a, static_cast<float>(r));
                    active_rows.push_back(a);
                }
            }
            outletList(2, num_rows, col_atoms.data());

            // Outlet 1: step float
            outletFloat(1, static_cast<float>(current_step));

            // Outlet 0: active row indices list
            if (!active_rows.empty()) {
                outletList(0, static_cast<int>(active_rows.size()), active_rows.data());
            }
        }
    }

    // Pad size and the position of every step and row, with the extra space at group breaks
    struct Layout {
        float pw = 2.0f, ph = 2.0f;
        std::vector<float> xs, ys;
    };
    Layout layout() const {
        Layout L;
        const float w = static_cast<float>(width());
        const float h = static_cast<float>(height());
        const float margin = 4.0f;
        const int nbx = breaksBefore(col_break, num_steps - 1);
        const int nby = breaksBefore(row_break, num_rows - 1);
        const float total_w = w - margin * 2.0f - gap_x * static_cast<float>(num_steps - 1) - group_gap_x * static_cast<float>(nbx);
        const float total_h = h - margin * 2.0f - gap_y * static_cast<float>(num_rows - 1) - group_gap_y * static_cast<float>(nby);
        L.pw = std::max(2.0f, total_w / static_cast<float>(num_steps));
        L.ph = std::max(2.0f, total_h / static_cast<float>(num_rows));
        L.xs.resize(static_cast<size_t>(num_steps));
        L.ys.resize(static_cast<size_t>(num_rows));
        float x = margin;
        for (int s = 0; s < num_steps; ++s) {
            if (s > 0) x += L.pw + gap_x + (col_break[static_cast<size_t>(s)] ? group_gap_x : 0.0f);
            L.xs[static_cast<size_t>(s)] = x;
        }
        float y = margin;
        for (int r = 0; r < num_rows; ++r) {
            if (r > 0) y += L.ph + gap_y + (row_break[static_cast<size_t>(r)] ? group_gap_y : 0.0f);
            L.ys[static_cast<size_t>(r)] = y;
        }
        return L;
    }

    // The ordinary gap belongs to the pad on its left/top (a drag crosses it); the space at a group break does not
    static int indexAt(const std::vector<float>& pos, float size, float gap, float v) {
        if (pos.empty() || v < pos.front()) return -1;
        const auto it = std::upper_bound(pos.begin(), pos.end(), v);
        const int i = static_cast<int>(it - pos.begin()) - 1;
        return v < pos[static_cast<size_t>(i)] + size + gap ? i : -1;
    }

    bool getCellAt(float x, float y, int& out_r, int& out_s) const {
        const Layout L = layout();
        const int s = indexAt(L.xs, L.pw, gap_x, x);
        const int r = indexAt(L.ys, L.ph, gap_y, y);
        if (r < 0 || s < 0) return false;
        out_r = r;
        out_s = s;
        return true;
    }

    void mousePressed(float x, float y, int /*btn*/, int /*mods*/) {
        int r, s;
        if (getCellAt(x, y, r, s)) {
            drag_paint_val = (grid[static_cast<size_t>(r)][static_cast<size_t>(s)] == 0) ? 1 : 0;
            grid[static_cast<size_t>(r)][static_cast<size_t>(s)] = static_cast<uint8_t>(drag_paint_val);
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void mouseDragged(float x, float y, float /*dx*/, float /*dy*/, int /*mods*/) {
        int r, s;
        if (getCellAt(x, y, r, s)) {
            if (grid[static_cast<size_t>(r)][static_cast<size_t>(s)] != drag_paint_val) {
                grid[static_cast<size_t>(r)][static_cast<size_t>(s)] = static_cast<uint8_t>(drag_paint_val);
                repaint(gramsci::LAYER_MAIN);
            }
        }
    }

    // Whether the voices that pass through a pad are all switched off
    bool padInactive(int r, int /*s*/) const {
        switch (mode) {
            case Mode::Rows: return !row_voice[static_cast<size_t>(r)].on;
            default: return false;
        }
    }
    // Where a voice (or the shared cursor, in sync mode) is
    bool isHead(int r, int s) const {
        switch (mode) {
            case Mode::Sync: return s == current_step;
            case Mode::Rows: return row_voice[static_cast<size_t>(r)].shown == s;
            case Mode::Paths: return false;                  // drawn with the color of each voice
            default: return false;
        }
    }
    // Displacement shown on a pad (the fixed part of the microtiming), in ms
    float padMicro(int r, int s) const {
        switch (mode) {
            case Mode::Rows: return microFixed(row_voice[static_cast<size_t>(r)], s);
            default: return 0.0f;
        }
    }
    gramsci::Color dimmed(const gramsci::Color& c) const {
        return gramsci::Color::lerp(c, c_bg, 1.0f - inactive_alpha);
    }

    void draw(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        const Layout L = layout();
        const float pw = L.pw, ph = L.ph;
        const float py = L.ys.empty() ? 4.0f : L.ys.front();
        const bool sync = (mode == Mode::Sync);

        // Container background
        g.setColor(c_bg);
        g.fillRoundedRect(0.5f, 0.5f, w - 1.0f, h - 1.0f, 4.0f);

        float r_corner = std::min(2.5f, std::min(pw, ph) * 0.35f);

        // 1. Draw Step Pads
        for (int s = 0; s < num_steps; ++s) {
            const float x = L.xs[static_cast<size_t>(s)];
            bool is_cursor_step = sync && (s == current_step);
            bool is_beat_start = (s % 4 == 0);

            // Beat group tint
            if (is_beat_start) {
                g.setColor(c_beat_marker);
                g.fillRect(x - gap_x * 0.5f, py - 1.0f, pw + gap_x, h - py * 2.0f + 2.0f);
            }

            for (int r = 0; r < num_rows; ++r) {
                const float y = L.ys[static_cast<size_t>(r)];
                bool active = (grid[static_cast<size_t>(r)][static_cast<size_t>(s)] > 0);
                const bool head = isHead(r, s);
                gramsci::Color on = on_colors.get(r, s, c_pad_on);
                gramsci::Color off = off_colors.get(r, s, c_pad_off);
                if (padInactive(r, s)) {                      // a switched-off voice: its own colors, or the usual ones faded
                    on = on_inactive.get(r, s, dimmed(on));
                    off = off_inactive.get(r, s, dimmed(off));
                }

                if (active) {
                    g.setColor(head ? gramsci::Color::lerp(on, c_flash, 0.3f) : on);
                    g.fillRoundedRect(x, y, pw, ph, r_corner);
                } else {
                    g.setColor(head ? gramsci::Color::lerp(off, c_cursor, 0.25f) : off);
                    g.fillRoundedRect(x, y, pw, ph, r_corner);
                }

                // microtiming: a bar on the side the cell is pulled to (left = early, right = late), longer for more ms
                if (!sync && lead_ticks > 0.0) {
                    const float ms = padMicro(r, s);
                    if (std::fabs(ms) >= 0.5f) {
                        const float bar = std::clamp(std::fabs(ms) / 40.0f, 0.15f, 1.0f) * pw * 0.5f;
                        g.setColor(c_cursor.withAlpha(0.9f));
                        g.fillRect(ms > 0 ? x + pw - bar : x, y + ph - 2.0f, bar, 2.0f);
                    }
                }

                // Pad border; a voice head has the cursor color
                if (head && !sync) {
                    g.setColor(c_cursor);
                    g.strokeRoundedRect(x, y, pw, ph, r_corner, 1.6f);
                } else {
                    g.setColor(active ? on : c_pad_border);
                    g.strokeRoundedRect(x, y, pw, ph, r_corner, 1.0f);
                }
            }

            // 2. Playhead cursor top marker & column glow
            if (is_cursor_step) {
                g.setColor(c_cursor);
                g.fillRect(x, 1.0f, pw, 2.5f);
                g.setColor(gramsci::Color(c_cursor.r, c_cursor.g, c_cursor.b, 35));
                g.fillRoundedRect(x - 0.5f, py - 1.0f, pw + 1.0f, h - py * 2.0f + 2.0f, r_corner);
            }
        }

        // 3. Free voices: the cell a voice has just played is lit with its color (later voices sit inside earlier ones)
        if (mode == Mode::Paths) {
            for (size_t vi = 0; vi < paths.size(); ++vi) {
                const PathVoice& p = paths[vi];
                if (!p.on || p.shown_r < 0 || p.shown_r >= num_rows || p.shown_c < 0 || p.shown_c >= num_steps) continue;
                gramsci::Color c = pathColor(vi);
                const int T = std::min(static_cast<int>(p.hist.size()), p.trail < 0 ? trail_g : p.trail);
                for (int a = 1; a <= T; ++a) {                    // the trail: the last cells, fading with age
                    const auto& hc = p.hist[p.hist.size() - static_cast<size_t>(a)];
                    if (hc.first < 0 || hc.first >= num_rows || hc.second < 0 || hc.second >= num_steps) continue;
                    const float k = 1.0f - static_cast<float>(a - 1) / static_cast<float>(std::max(1, p.trail < 0 ? trail_g : p.trail));
                    g.setColor(c.withAlpha(0.42f * k * k));
                    g.fillRoundedRect(L.xs[static_cast<size_t>(hc.second)] + 1.0f, L.ys[static_cast<size_t>(hc.first)] + 1.0f,
                                      std::max(2.0f, pw - 2.0f), std::max(2.0f, ph - 2.0f), r_corner);
                }
                int under = 0;
                for (size_t vj = 0; vj < vi; ++vj)
                    if (paths[vj].on && paths[vj].shown_r == p.shown_r && paths[vj].shown_c == p.shown_c) ++under;
                const float x = L.xs[static_cast<size_t>(p.shown_c)], y = L.ys[static_cast<size_t>(p.shown_r)];
                const float in = 1.0f + 3.0f * static_cast<float>(under);
                const float iw = std::max(2.0f, pw - 2.0f * in), ih = std::max(2.0f, ph - 2.0f * in);
                if (!p.muted) {                                   // a muted voice keeps running as an empty ring
                    g.setColor(c.withAlpha(0.45f));
                    g.fillRoundedRect(x + in, y + in, iw, ih, r_corner);
                }
                g.setColor(c);
                g.strokeRoundedRect(x + in, y + in, iw, ih, r_corner, p.muted ? 1.5f : 2.0f);
            }
            // the cycle: one segment per beat along the top edge, the current one lit; the voices that wait for the
            // next cycle are dots at the right end (filled = coming in, ring = going out)
            if (cycle_beats > 0) {
                const long ct = cycleTicks();
                const long done = running ? mk : 0;
                const int cur = (done > 0) ? static_cast<int>(((done - 1) % ct) / std::max(1, divisions)) : -1;
                const float sw = (w - 8.0f) / static_cast<float>(cycle_beats);
                for (int b = 0; b < cycle_beats; ++b) {
                    g.setColor(b == cur ? c_cursor : c_cursor.withAlpha(0.22f));
                    g.fillRect(4.0f + sw * static_cast<float>(b) + 0.5f, 0.5f, std::max(1.0f, sw - 1.0f), 2.0f);
                }
                float dx = w - 8.0f;
                for (size_t vi = paths.size(); vi-- > 0;) {
                    if (paths[vi].pend == 0) continue;
                    g.setColor(pathColor(vi));
                    if (paths[vi].pend == 1) g.fillEllipse(dx - 4.0f, 3.0f, 5.0f, 5.0f);
                    else g.strokeEllipse(dx - 4.0f, 3.0f, 5.0f, 5.0f, 1.2f);
                    dx -= 8.0f;
                }
            }
        }
    }

    // In the voice modes a bang gives every voice one tick (an outside clock for the voices); a float does nothing
    void onBang(int) {
        if (mode == Mode::Sync) { stepTo(current_step + 1, true); return; }
        if (mode == Mode::Paths) {          // an outside master clock: a voice steps every <ratio> bangs, after <phase> of them
            cycleBoundary(mtick, 0.0, false);
            for (int i = 0; i < static_cast<int>(paths.size()); ++i) {
                const PathVoice& p = paths[static_cast<size_t>(i)];
                if (!p.on) continue;
                const long every = std::max(1L, std::lround(p.ratio));
                if ((((mtick - std::lround(p.phase)) % every) + every) % every == 0) tickPath(i, true);
            }
            ++mtick;
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        eachActiveVoice([&](bool row, int i, Voice& v) { tickVoice(row, i, v, true); });
        repaint(gramsci::LAYER_MAIN);
    }

    void onFloat(int, float f) {
        if (mode == Mode::Sync) stepTo(static_cast<int>(f), true);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;

        if (sel == "reset") {
            current_step = -1;
            resetVoices();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "step" && argc > 0) {
            if (mode == Mode::Sync) stepTo(static_cast<int>(atom_getfloat(&argv[0])), true);
        } else if (sel == "clear") {
            initGrid();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "random") {
            const float density = argc > 0 ? std::clamp(atom_getfloat(&argv[0]), 0.0f, 1.0f) : 0.25f;
            std::bernoulli_distribution on(density);
            for (auto& row : grid)
                for (auto& cell : row) cell = on(rng) ? 1 : 0;
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "set" && argc >= 3) {
            int r = static_cast<int>(atom_getfloat(&argv[0]));
            int st = static_cast<int>(atom_getfloat(&argv[1]));
            int v = static_cast<int>(atom_getfloat(&argv[2]));
            if (r >= 0 && r < num_rows && st >= 0 && st < num_steps) {
                grid[static_cast<size_t>(r)][static_cast<size_t>(st)] = (v > 0) ? 1 : 0;
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (voiceMessage(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "breakcols" || sel == "breakrows") {
            setBreaks(sel == "breakcols", argc, argv);
            repaint(gramsci::LAYER_MAIN);
        } else if (setCellColors(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // [breakcols i j ...( / [breakrows i j ...(: extra space before those steps / rows; no number removes them all
    void setBreaks(bool columns, int argc, t_atom* argv) {
        auto& br = columns ? col_break : row_break;
        std::fill(br.begin(), br.end(), static_cast<uint8_t>(0));
        for (int k = 0; k < argc; ++k) {
            const int i = static_cast<int>(atom_getfloat(&argv[k]));
            if (i > 0 && i < static_cast<int>(br.size())) br[static_cast<size_t>(i)] = 1;
        }
        (columns ? group_x : group_y) = 0;              // an explicit list replaces the regular groups
    }

    // cellcolorons/off <row> <step> <color>, rowcolorons/off <row> <color>, colcolorons/off <step> <color>,
    // colorreset. "none" gives the pad back to the row, column or general color (same words as gr.mtx.ctl)
    bool setCellColors(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "colorreset" || sel == "resetcolors") {
            on_colors.clear();
            off_colors.clear();
            on_inactive.clear();
            off_inactive.clear();
            return true;
        }
        auto ends = [&](const char* suffix) {
            const size_t n = std::string(suffix).size();
            return sel.size() > n && sel.compare(sel.size() - n, n, suffix) == 0;
        };
        // rowcolorinons / colcolorinoffs: the colors a voice has while it is switched off (rows and columns only)
        const bool inactive = ends("colorinons") || ends("colorinoffs");
        const bool lit = ends("colorons") || ends("colorinons");
        const bool empty = ends("coloroffs") || ends("colorinoffs");
        if (!lit && !empty) return false;
        const size_t suffix_len = inactive ? (lit ? 10 : 11) : (lit ? 8 : 9);
        const std::string target = sel.substr(0, sel.size() - suffix_len);
        const int keys = target == "cell" ? 2 : (target == "row" || target == "col") ? 1 : 0;
        if (keys == 0 || argc <= keys || (inactive && target == "cell")) return false;
        ColorOverrides& set = inactive ? (lit ? on_inactive : off_inactive) : (lit ? on_colors : off_colors);
        const int i = static_cast<int>(atom_getfloat(&argv[0]));
        const int j = keys == 2 ? static_cast<int>(atom_getfloat(&argv[1])) : 0;
        std::optional<gramsci::Color>* slot = nullptr;
        if (target == "cell" && i >= 0 && i < num_rows && j >= 0 && j < num_steps) slot = &set.cell[static_cast<size_t>(i * num_steps + j)];
        else if (target == "row" && i >= 0 && i < num_rows) slot = &set.row[static_cast<size_t>(i)];
        else if (target == "col" && i >= 0 && i < num_steps) slot = &set.col[static_cast<size_t>(i)];
        if (!slot) return false;
        if (argv[keys].a_type == A_SYMBOL && std::string(atom_getsymbol(&argv[keys])->s_name) == "none") slot->reset();
        else *slot = readCellColor(argc - keys, argv + keys, lit ? c_pad_on : c_pad_off);
        return true;
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "mode") setMode(argc, argv);
        else if (sel == "div") {
            divisions = std::clamp(static_cast<int>(v), 1, 64);
            const double ms = tempoMs(bpm, divisions);
            for (auto& vo : row_voice) vo.step_ms = ms;
        }
        else if (sel == "emitoff") emit_off = (v != 0.0f);
        else if (sel == "trail") trail_g = std::clamp(static_cast<int>(v), 0, 64);
        else if (sel == "inactivealpha") inactive_alpha = std::clamp(v, 0.0f, 1.0f);
        else if (sel == "gap") {
            gap_x = gap_y = std::clamp(v, 0.0f, 50.0f);
            if (argc >= 2) gap_y = std::clamp(atom_getfloat(&argv[1]), 0.0f, 50.0f);
        }
        else if (sel == "gapx") gap_x = std::clamp(v, 0.0f, 50.0f);
        else if (sel == "gapy") gap_y = std::clamp(v, 0.0f, 50.0f);
        else if (sel == "groupgapx") group_gap_x = std::clamp(v, 0.0f, 100.0f);
        else if (sel == "groupgapy") group_gap_y = std::clamp(v, 0.0f, 100.0f);
        else if (sel == "groupx") { group_x = std::clamp(static_cast<int>(v), 0, 128); applyGroups(true); }
        else if (sel == "groupy") { group_y = std::clamp(static_cast<int>(v), 0, 64); applyGroups(false); }
        else if (sel == "rows") resizeGrid(static_cast<int>(v), num_steps);
        else if (sel == "steps") resizeGrid(num_rows, static_cast<int>(v));
        else if (sel == "dark") { setTheme(v != 0.0f); clearThemeName(); }
        else if (sel == "accent") c_pad_on = Color::fromParam(argc, argv, c_pad_on);
        else if (sel == "padoff") c_pad_off = Color::fromParam(argc, argv, c_pad_off);
        else if (sel == "border") c_pad_border = Color::fromParam(argc, argv, c_pad_border);
        else if (sel == "cursor") c_cursor = Color::fromParam(argc, argv, c_cursor);
        else if (sel == "beat") {
            const uint8_t alpha = c_beat_marker.a;      // the beat shading stays translucent
            c_beat_marker = Color::fromParam(argc, argv, c_beat_marker);
            c_beat_marker.a = alpha;
        } else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void savePreset(StateWriter& w) {          // the pattern; spacing and colors are appearance
        for (size_t r = 0; r < grid.size(); ++r) {
            Atoms a{static_cast<float>(r)};
            for (const auto cell : grid[r]) a.f(static_cast<float>(cell));
            w.msg("cells", a);
        }
    }
    // Only what differs from a new voice; the global tempo comes first (bpm and div are not saved as properties)
    void saveVoices(StateWriter& w) {
        w.msg("bpm", Atoms{static_cast<float>(bpm), static_cast<float>(divisions)});
        if (cycle_beats > 0) w.msg("pathcycle", Atoms{static_cast<float>(cycle_beats)});
        if (!paths.empty()) {
            w.msg("paths", Atoms{static_cast<float>(paths.size())});
            for (size_t i = 0; i < paths.size(); ++i) {
                const PathVoice& p = paths[i];
                const float vi = static_cast<float>(i);
                if (p.sr != 0 || p.sc != 0) w.msg("pathpos", Atoms{vi, static_cast<float>(p.sr), static_cast<float>(p.sc)});
                if (p.moves.size() != 1 || p.moves[0] != std::make_pair(0, 1)) {
                    Atoms a{vi};
                    for (const auto& mv : p.moves) a.f(static_cast<float>(mv.second)).f(static_cast<float>(-mv.first));
                    w.msg("pathxy", a);
                }
                if (p.wrap != 0) w.msg("pathwrap", Atoms{vi, 1.0f});
                if (p.ratio != 1.0) w.msg("pathdiv", Atoms{vi, static_cast<float>(p.ratio)});
                if (p.phase > 0.0) w.msg("pathphase", Atoms{vi, static_cast<float>(p.phase)});
                if (!p.on) w.msg("pathsw", Atoms{vi, 0.0f});
                if (p.muted) w.msg("pathmute", Atoms{vi, 1.0f});
                if (p.trail >= 0) w.msg("pathtrail", Atoms{vi, static_cast<float>(p.trail)});
                if (p.has_color) { Atoms a{vi}; a.s(p.color.toHex()); w.msg("pathcolor", a); }
                if (!p.micro.empty()) { Atoms a{vi}; for (const float m : p.micro) a.f(m); w.msg("pathmicro", a); }
                if (p.humanize > 0.0f) w.msg("pathhumanize", Atoms{vi, p.humanize});
            }
        }
        if (!micro_pat.empty()) { Atoms a; for (const float m : micro_pat) a.f(m); w.msg("micro", a); }
        if (humanize_g > 0.0f) w.msg("humanize", Atoms{humanize_g});
        if (micro_amt != 1.0f) w.msg("microamt", Atoms{micro_amt});
        if (!micro_pct) w.msg("microunit", Atoms{}.s("ms"));
        const double base = tempoMs(bpm, divisions);
        {
            const auto& vv = row_voice;
            for (size_t i = 0; i < vv.size(); ++i) {
                const Voice& v = vv[i];
                const char* axis = "row";
                auto head = [&]() { return Atoms{}.s(axis).f(static_cast<float>(i)); };
                if (!v.on) { Atoms a = head(); a.f(0.0f); w.msg("sw", a); }
                if (v.len > 0) { Atoms a = head(); a.f(static_cast<float>(v.len)); w.msg("len", a); }
                if (std::fabs(v.step_ms - base) > 1e-6) { Atoms a = head(); a.f(static_cast<float>(v.step_ms)); w.msg("ms", a); }
                if (!v.micro.empty()) { Atoms a = head(); for (const float m : v.micro) a.f(m); w.msg("micro", a); }
                if (v.humanize > 0.0f) { Atoms a = head(); a.f(v.humanize); w.msg("humanize", a); }
                if (v.delay_ms > 0.0) { Atoms a = head(); a.f(static_cast<float>(v.delay_ms)); w.msg("delay", a); }
                if (v.dirpat.size() != 1 || v.dirpat[0] != 1) {
                    Atoms a = head();
                    for (const int d : v.dirpat) a.f(static_cast<float>(d));
                    w.msg("dirpat", a);
                }
                if (v.beatpat.size() != 1 || v.beatpat[0] != 1.0f) {
                    Atoms a = head();
                    for (const float b : v.beatpat) a.f(b);
                    w.msg("beatpat", a);
                }
            }
        }
    }
    void saveState(StateWriter& w) {
        savePreset(w);
        saveVoices(w);
        // explicit break lists (regular groups come back with the groupx / groupy properties)
        for (const bool columns : {true, false}) {
            const auto& br = columns ? col_break : row_break;
            if ((columns ? group_x : group_y) != 0) continue;
            Atoms a;
            bool any = false;
            for (size_t i = 0; i < br.size(); ++i)
                if (br[i]) { a.f(static_cast<float>(i)); any = true; }
            if (any) w.msg(columns ? "breakcols" : "breakrows", a);
        }
        w.msg("resetcolors");
        saveColors(w, on_colors, "cellcolorons", "rowcolorons", "colcolorons");
        saveColors(w, off_colors, "cellcoloroffs", "rowcoloroffs", "colcoloroffs");
        saveColors(w, on_inactive, "cellcolorinons", "rowcolorinons", "colcolorinons");
        saveColors(w, off_inactive, "cellcolorinoffs", "rowcolorinoffs", "colcolorinoffs");
    }
    bool savesProperty(const std::string& m) const { return m != "bpm" && m != "div" && m != "paths" && m != "pathcycle"; }   // saved with the voices
    void saveColors(StateWriter& w, const ColorOverrides& set, const char* cell, const char* row, const char* col) {
        for (size_t i = 0; i < set.cell.size(); ++i)
            if (set.cell[i]) {
                const float r = static_cast<float>(static_cast<int>(i) / set.cols);
                const float c = static_cast<float>(static_cast<int>(i) % set.cols);
                w.msg(cell, Atoms{r, c}.s(set.cell[i]->toHex()));
            }
        for (size_t i = 0; i < set.row.size(); ++i)
            if (set.row[i]) w.msg(row, Atoms{static_cast<float>(i)}.s(set.row[i]->toHex()));
        for (size_t i = 0; i < set.col.size(); ++i)
            if (set.col[i]) w.msg(col, Atoms{static_cast<float>(i)}.s(set.col[i]->toHex()));
    }
    void restoreState(const char* s, int argc, t_atom* argv) {
        const std::string sel = s;
        if (sel == "breakcols" || sel == "breakrows") { setBreaks(sel == "breakcols", argc, argv); return; }
        if (setCellColors(sel, argc, argv)) return;
        if (sel != "cells") { voiceMessage(sel, argc, argv); return; }
        if (argc < 1) return;
        const int r = static_cast<int>(atom_getfloat(&argv[0]));
        if (r < 0 || r >= static_cast<int>(grid.size())) return;
        auto& row = grid[static_cast<size_t>(r)];
        for (size_t c = 0; c < row.size() && static_cast<int>(c) + 1 < argc; ++c)
            row[c] = atom_getfloat(&argv[c + 1]) > 0.0f ? 1 : 0;
    }
    // no presetOutput(): the pattern goes out when the sequencer steps

    void declareProperties(PropertyBuilder& b) {
        b.section("General");
        b.addInt("Rows (tracks)", "rows", num_rows, 1, 64);
        b.addInt("Steps", "steps", num_steps, 1, 128);

        b.section("Playback");
        b.addCombo("Mode (sync = outside clock)", "mode", static_cast<int>(mode), {"sync", "row", "paths"});
        b.addInt("Free voices (mode paths)", "paths", static_cast<int>(paths.size()), 0, 64);
        b.addInt("Cycle length in beats (0 = none)", "pathcycle", cycle_beats, 0, 256);
        b.addInt("Trail of the voices (steps, 0 = none)", "trail", trail_g, 0, 64);
        b.addFloat("Tempo (bpm)", "bpm", static_cast<float>(bpm), 1.0f, 999.0f);
        b.addInt("Steps per beat", "div", divisions, 1, 64);
        b.addBool("Send empty cells too", "emitoff", emit_off);
        {
            std::string pat;
            for (const float m : micro_pat) { char buf[32]; std::snprintf(buf, sizeof buf, "%g", static_cast<double>(m)); pat += (pat.empty() ? "" : " ") + std::string(buf); }
            b.addText("Microtiming pattern", "micro", pat.c_str());
        }
        b.addCombo("Microtiming unit", "microunit", micro_pct ? 0 : 1, {"percent of the step", "milliseconds"});
        b.addFloat("Microtiming amount", "microamt", micro_amt, 0.0f, 4.0f);
        b.addFloat("Random displacement", "humanize", humanize_g, 0.0f, kMaxMicro);
        b.addFloat("Switched-off voice opacity", "inactivealpha", inactive_alpha, 0.0f, 1.0f);

        b.section("Spacing");
        b.addFloat("Gap between steps", "gapx", gap_x, 0.0f, 50.0f);
        b.addFloat("Gap between rows", "gapy", gap_y, 0.0f, 50.0f);
        b.addInt("Group steps every (0 = none)", "groupx", group_x, 0, 128);
        b.addFloat("Space between step groups", "groupgapx", group_gap_x, 0.0f, 100.0f);
        b.addInt("Group rows every (0 = none)", "groupy", group_y, 0, 64);
        b.addFloat("Space between row groups", "groupgapy", group_gap_y, 0.0f, 100.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Active pad", "accent", c_pad_on.toHex().c_str());
        b.addColor("Empty pad", "padoff", c_pad_off.toHex().c_str());
        b.addColor("Pad border", "border", c_pad_border.toHex().c_str());
        b.addColor("Cursor", "cursor", c_cursor.toHex().c_str());
        b.addColor("Beat shading", "beat", c_beat_marker.toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (voiceMessage(method, argc, argv) || setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }
};

extern "C" void setup_gr0x2emtx0x2estep(void) {
    PxSeq::registerClass("gr.mtx.step");
}
