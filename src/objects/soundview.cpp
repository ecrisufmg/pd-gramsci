/**
 * @file soundview.cpp
 * @brief gr.soundview~ - envelope view of the audio arriving at the object, with a discrete level meter
 *
 * - @channels N: N signal inlets. @mode mix (one trace, the average of the channels) or separate
 *   (one lane per channel, with its own level meter and clip light).
 * - @buffer N: size of the window shown, in samples (64 .. 131072, default 4096).
 * - Each display column is the min/max envelope of its slice of the window.
 * - @view scroll (default): the window slides, the newest audio enters at the right.
 *   @view sweep: a ruler moves from left to right and each new slice is drawn at the ruler,
 *   overwriting the previous pass (the part ahead of the ruler is shown dimmed).
 * - Level meter per channel: LED segments from @dbmin to 0 dBFS (peak with ballistics, or RMS with
 *   @meter rms), a white peak-hold tick, and a clip light (sample >= 1.0) that stays lit until a click
 *   or "reset". The readout shows the highest level in dBFS (hidden when the box is too narrow).
 * - Outlet: list of the levels (dBFS per channel) on "bang", or at @datafps.
 * - "vu 1" / "vu 0" (or @vu) shows or hides the whole level meter (LEDs, clip light, readout); hidden,
 *   the waveform takes the full height. The meter is thin and uses little space.
 * - Messages: reset, buffer N, view scroll|sweep, vu 0|1, mode mix|separate, gain X, meter peak|rms, readout 0|1, freeze 0|1,
 *   dbmin X, decay X, hold ms, leds N, guifps N, datafps N, fontsize N, dark 0|1, bgcolor, wavecolor, textcolor,
 *   bordercolor. Every message but reset has a field in the properties panel (freeze excepted).
 * - Themes (gr_theme.h): @theme and [theme name(.
 */

#include "gramsci.hpp"

class GrSoundview : public gramsci::Object<GrSoundview> {
public:
    static constexpr uint32_t RING = 1u << 17;   // samples kept per channel
    static constexpr uint32_t MASK = RING - 1;

    int channels = 1;
    bool separate = false;
    bool sweep = false;
    int buffer = 4096;
    float gain = 1.0f;
    bool meter_rms = false;
    bool show_readout = true;
    bool show_vu = true;
    bool freeze = false;
    int leds = 12;
    float db_min = -60.0f;
    float decay_dbs = 30.0f;     // meter fall, dB per second
    float hold_ms = 1500.0f;     // peak-hold time
    float data_fps = 0.0f;
    float fontsize = 0.0f;
    float sr = 48000.0f;
    bool dark = true;

    gramsci::Color c_bg, c_border, c_wave, c_ok, c_warn, c_clip, c_off, c_text, c_mark;
    float warn_db = -12.0f, clip_db = -3.0f;

    // written by the audio thread, read by the GUI
    std::vector<std::vector<float>> ring;
    std::atomic<uint64_t> wpos{0};

    // GUI-side state (clock thread, under the state lock)
    uint64_t rpos = 0;
    std::vector<float> level, hold_db;
    std::vector<double> hold_t;
    std::vector<char> clipped;
    double last_t = 0.0;
    t_clock* tick_clock = nullptr;
    t_clock* data_clock = nullptr;      // level output, at its own rate (@datafps), whatever the redraw rate

    ~GrSoundview() {
        stopRenderWorker();     // before the members it draws from are destroyed
        if (tick_clock) clock_free(tick_clock);
        if (data_clock) clock_free(data_clock);
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        if (dark) {
            c_bg = Color(37, 42, 54, 255);  c_border = Color(60, 67, 82, 255);
            c_wave = Color(111, 143, 224, 255);  c_text = Color(134, 142, 156, 255);
            c_off = Color(58, 64, 80, 255);  c_mark = Color(235, 238, 245, 255);
        } else {
            c_bg = Color(236, 238, 242, 255);  c_border = Color(190, 195, 205, 255);
            c_wave = Color(60, 95, 190, 255);  c_text = Color(80, 88, 104, 255);
            c_off = Color(205, 209, 218, 255);  c_mark = Color(37, 42, 54, 255);
        }
        c_ok = Color(95, 184, 138, 255);
        c_warn = Color(214, 170, 96, 255);
        c_clip = Color(214, 80, 100, 255);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.surface;  c_border = t.border;
        c_wave = t.wave;
        c_text = gramsci::Color::lerp(t.textDim, t.text, 0.5f);      // small readout: between the two text roles
        c_off = t.well;  c_mark = t.playhead;
        c_ok = t.vu;
        c_warn = t.pause;
        c_clip = t.rec;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        channels = std::clamp(static_cast<int>(p.getFloat("channels ch", p.getPositionalFloat(0, 1.0f))), 1, 16);
        separate = p.getString("mode", "mix") == "separate";
        sweep = p.getString("view", "scroll") == "sweep";
        buffer = clampBuffer(p.getFloat("buffer buffersize size", 4096.0f));
        gain = std::max(0.0f, p.getFloat("gain", 1.0f));
        meter_rms = p.getString("meter", "peak") == "rms";
        show_readout = p.getBool("readout", true);
        show_vu = p.getBool("vu", true);
        leds = static_cast<int>(std::clamp(p.getFloat("leds", 12.0f), 4.0f, 64.0f));
        db_min = std::min(-12.0f, p.getFloat("dbmin", -60.0f));
        decay_dbs = std::max(1.0f, p.getFloat("decay", 30.0f));
        hold_ms = std::max(0.0f, p.getFloat("hold", 1500.0f));
        data_fps = std::clamp(p.getFloat("datafps", 0.0f), 0.0f, 1000.0f);
        fontsize = p.getFloat("fontsize fs", 0.0f);
        float w = p.getFloat("width w", 220.0f);
        float h = p.getFloat("height h", 80.0f);
        float gfps = p.getFloat("guifps fps", 30.0f);
        setGuiFps(gfps > 0 ? gfps : 30.0f);
        sr = std::max(1.0f, sys_getsr());

        setTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);
        c_bg = colorArg(p, "bgcolor bg", c_bg);
        c_wave = colorArg(p, "wavecolor color", c_wave);
        c_text = colorArg(p, "textcolor text", c_text);
        c_border = colorArg(p, "bordercolor border", c_border);
        freeze = p.getBool("freeze", false);

        ring.assign(static_cast<size_t>(channels), std::vector<float>(RING, 0.0f));
        level.assign(static_cast<size_t>(channels), -200.0f);
        hold_db.assign(static_cast<size_t>(channels), -200.0f);
        hold_t.assign(static_cast<size_t>(channels), 0.0);
        clipped.assign(static_cast<size_t>(channels), 0);

        tick_clock = clock_new(this, reinterpret_cast<t_method>(&GrSoundview::onTick));
        createSignalInlets(channels);
        createOutlets(1);
        setResizable(true, 60, 40, false);
        setSize(w, h);

        last_t = clock_getlogicaltime();
        clock_delay(tick_clock, 1000.0 / static_cast<double>(guiFps()));
        data_clock = clock_new(this, reinterpret_cast<t_method>(&GrSoundview::onDataTick));
        scheduleData();
    }

    void scheduleData() {
        if (!data_clock) return;
        if (data_fps > 0.0f) clock_delay(data_clock, 1000.0 / static_cast<double>(data_fps));
        else clock_unset(data_clock);
    }

    static void onDataTick(GrSoundview* self) {
        self->scheduleData();
        {
            gramsci::StateLock lk(self->stateMutex());
            if (!self->freeze) self->process();
        }
        self->emitLevels();
    }

    // -------------------------------------------------------------------- DSP
    void dspInit(float samplerate, int) { sr = samplerate; }

    // audio thread: only copies the input into the rings
    void performDsp(int n, const float* const* ins, float* const*) {
        const uint64_t w = wpos.load(std::memory_order_relaxed);
        for (int c = 0; c < channels; ++c) {
            float* r = ring[static_cast<size_t>(c)].data();
            const float* in = ins[c];
            for (int i = 0; i < n; ++i) r[(w + static_cast<uint64_t>(i)) & MASK] = in[i];
        }
        wpos.store(w + static_cast<uint64_t>(n), std::memory_order_release);
    }

    // ---------------------------------------------------------------- drawing
    struct Layout {
        float pad = 6.0f;
        float wx = 0, wy = 0, ww = 0, wh = 0;      // waveform area
        float vx = 0, vy = 0, vw = 0, row = 0, rowGap = 0;   // level meter rows
        int rows = 1;
        float readX = 0, readW = 0, fs = 10.0f;
        bool showVu = true;
    };

    Layout layout() const {
        Layout L;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        L.pad = std::clamp(std::min(W, H) * 0.07f, 4.0f, 10.0f);
        L.fs = fontsize > 0.0f ? fontsize : std::clamp(H * 0.095f, 7.0f, 13.0f);
        L.rows = separate ? channels : 1;
        L.row = std::clamp(H * 0.04f, 3.0f, 5.0f);       // thin meter rows
        L.rowGap = 2.0f;
        if (L.rows * L.row + (L.rows - 1) * L.rowGap > H * 0.5f) {     // many channels, small box: thinner meters
            L.rowGap = 1.0f;
            L.row = std::max(1.0f, (H * 0.5f - (L.rows - 1) * L.rowGap) / static_cast<float>(L.rows));
        }
        const float vuH = L.rows * L.row + (L.rows - 1) * L.rowGap;
        L.showVu = show_vu && H >= 36.0f && vuH + 14.0f + 2.0f * L.pad <= H;
        const float vuBlock = L.showVu ? vuH + 6.0f : 0.0f;
        L.wx = L.pad; L.wy = L.pad; L.ww = W - 2.0f * L.pad;
        L.wh = std::max(8.0f, H - 2.0f * L.pad - vuBlock);
        L.vy = L.wy + L.wh + 6.0f;
        L.readW = (show_readout && show_vu) ? textWidth("-88 dBFS", L.fs) + 4.0f : 0.0f;
        if (W - 2.0f * L.pad - L.readW - L.row * 2.0f - 14.0f < 30.0f) L.readW = 0.0f;     // no room for the readout
        L.vx = L.pad;
        L.vw = std::max(30.0f, std::min(W * 0.45f, W - 2.0f * L.pad - L.readW - L.row * 2.0f - 14.0f));
        L.readX = W - L.pad - L.readW;
        return L;
    }

    // In sweep mode two passes must fit in the ring
    int effBuffer() const { return sweep ? std::min(buffer, static_cast<int>(RING / 2)) : buffer; }

    // Column under the ruler (sweep) for a given number of columns; -1 in scroll mode
    int cursorColumn(int cols) const {
        if (!sweep) return -1;
        const int64_t B = effBuffer();
        const int64_t w = static_cast<int64_t>(wpos.load(std::memory_order_acquire));
        return static_cast<int>(((w % B) * cols) / B);
    }

    // envelope of channel c (or the mix when c < 0), one entry per column.
    // scroll: the last `buffer` samples. sweep: the latest sample of each slot of a `buffer`-long frame.
    void envelope(int c, int cols, std::vector<std::pair<float, float>>& out) const {
        out.assign(static_cast<size_t>(cols), {0.0f, 0.0f});
        const int64_t w = static_cast<int64_t>(wpos.load(std::memory_order_acquire));
        const int64_t B = effBuffer();
        const int64_t frame = sweep ? (w / B) * B : w - B;     // sample where column 0 starts
        for (int k = 0; k < cols; ++k) {
            int64_t a = frame + (B * k) / cols;
            int64_t b = frame + (B * (k + 1)) / cols;
            if (sweep) {
                if (a >= w) { a -= B; b -= B; }     // not reached in this pass yet: previous pass
                else if (b > w) b = w;              // the ruler is inside this column
            }
            if (b <= a) b = a + 1;
            float mn = 1e9f, mx = -1e9f;
            for (int64_t i = a; i < b; ++i) {
                if (i < 0) { mn = std::min(mn, 0.0f); mx = std::max(mx, 0.0f); continue; }
                float v;
                if (c >= 0) {
                    v = ring[static_cast<size_t>(c)][static_cast<uint64_t>(i) & MASK];
                } else {
                    float sum = 0.0f;
                    for (int ch = 0; ch < channels; ++ch) sum += ring[static_cast<size_t>(ch)][static_cast<uint64_t>(i) & MASK];
                    v = sum / static_cast<float>(channels);
                }
                mn = std::min(mn, v);
                mx = std::max(mx, v);
            }
            out[static_cast<size_t>(k)] = {mn, mx};
        }
    }

    void drawWave(gramsci::Graphics& g, float x, float y, float w, float h, int c, std::vector<std::pair<float, float>>& env) const {
        const int cols = std::max(2, static_cast<int>(w));
        envelope(c, cols, env);
        const float mid = y + h * 0.5f;
        const float half = h * 0.5f - 1.0f;
        g.setColor(c_wave.withAlpha(0.35f));
        g.drawLine(x, mid, x + w, mid, 1.0f);
        const int cur = cursorColumn(cols);
        for (int k = 0; k < cols; ++k) {
            g.setColor(cur >= 0 && k > cur ? c_wave.withAlpha(0.4f) : c_wave);   // sweep: old pass ahead of the ruler is dimmed
            const float px = x + (w * static_cast<float>(k)) / static_cast<float>(cols);
            float mn = std::clamp(env[static_cast<size_t>(k)].first * gain, -1.0f, 1.0f);
            float mx = std::clamp(env[static_cast<size_t>(k)].second * gain, -1.0f, 1.0f);
            float y1 = mid - mx * half, y2 = mid - mn * half;
            if (y2 - y1 < 1.0f) { y1 -= 0.5f; y2 += 0.5f; }
            g.drawLine(px, y1, px, y2, 1.0f);
        }
        if (cur >= 0) {                                         // the ruler
            const float rx = x + (w * (static_cast<float>(cur) + 0.5f)) / static_cast<float>(cols);
            g.setColor(c_mark.withAlpha(0.8f));
            g.drawLine(rx, y + 1.0f, rx, y + h - 1.0f, 1.0f);
        }
    }

    float dbToFrac(float db) const { return std::clamp((db - db_min) / (0.0f - db_min), 0.0f, 1.0f); }

    void drawMeter(gramsci::Graphics& g, const Layout& L, float y, float levelDb, float holdDbv, bool clip) const {
        const int n = leds;
        const float gap = 1.0f;
        const float segW = (L.vw - gap * (n - 1)) / static_cast<float>(n);
        const float frac = dbToFrac(levelDb);
        for (int i = 0; i < n; ++i) {
            const float x = L.vx + i * (segW + gap);
            const float segDb = db_min + (static_cast<float>(i) + 0.5f) / static_cast<float>(n) * (0.0f - db_min);
            const bool lit = (static_cast<float>(i) + 0.5f) / static_cast<float>(n) <= frac;
            if (lit) g.setColor(segDb >= clip_db ? c_clip : segDb >= warn_db ? c_warn : c_ok);
            else g.setColor(c_off);
            g.fillRoundedRect(x, y, std::max(1.0f, segW), L.row, std::min(1.0f, L.row * 0.3f));
        }
        const float hf = dbToFrac(holdDbv);
        if (hf > 0.0f) {                                    // peak-hold tick
            g.setColor(c_mark);
            const float hx = L.vx + hf * L.vw;
            g.fillRect(hx - 0.5f, y - 1.0f, 1.0f, L.row + 2.0f);
        }
        // clip light
        const float d = L.row + 1.0f;
        const float cx = L.vx + L.vw + 6.0f, cy = y + L.row * 0.5f - d * 0.5f;
        if (clip) { g.setColor(c_clip); g.fillEllipse(cx, cy, d, d); }
        else { g.setColor(c_clip.withAlpha(0.55f)); g.strokeEllipse(cx + 0.5f, cy + 0.5f, d - 1.0f, d - 1.0f, 1.0f); }
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 8.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 8.0f, 1.0f);

        const Layout L = layout();
        std::vector<std::pair<float, float>> env;
        if (separate && channels > 1) {
            const float laneH = L.wh / static_cast<float>(channels);
            for (int c = 0; c < channels; ++c) drawWave(g, L.wx, L.wy + c * laneH, L.ww, laneH, c, env);
        } else {
            drawWave(g, L.wx, L.wy, L.ww, L.wh, -1, env);
        }

        if (!L.showVu) return;
        if (separate && channels > 1) {
            for (int c = 0; c < channels; ++c) {
                const size_t k = static_cast<size_t>(c);
                drawMeter(g, L, L.vy + c * (L.row + L.rowGap), level[k], hold_db[k], clipped[k] != 0);
            }
        } else {
            // mix: one meter showing the loudest channel
            drawMixMeter(g, L);
        }
        if (L.readW > 0.0f) {
            float m = -200.0f;
            for (float v : level) m = std::max(m, v);
            char b[32];
            if (m <= -150.0f) std::snprintf(b, sizeof(b), "-inf dBFS");
            else std::snprintf(b, sizeof(b), "%.0f dBFS", static_cast<double>(m));
            const float vuH = L.rows * L.row + (L.rows - 1) * L.rowGap;
            g.setColor(c_text);
            const std::string t = b;
            drawTextCY(g, t, L.readX + L.readW - textWidth(t, L.fs), L.vy + vuH * 0.5f, L.readW + 8.0f, L.fs);
        }
    }

    // mix mode: one meter for the whole signal (loudest channel, any clip, highest hold)
    void drawMixMeter(gramsci::Graphics& g, const Layout& L) const {
        float lv = -200.0f, hd = -200.0f;
        bool clip = false;
        for (int c = 0; c < channels; ++c) {
            const size_t k = static_cast<size_t>(c);
            lv = std::max(lv, level[k]);
            hd = std::max(hd, hold_db[k]);
            clip = clip || clipped[k] != 0;
        }
        drawMeter(g, L, L.vy, lv, hd, clip);
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float, float, int, int) { resetMeters(); }

    // --------------------------------------------------------------- messages
    void onBang(int) { emitLevels(); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "reset" || sel == "clear") resetMeters();
        else if (setParam(sel, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "buffer" || sel == "buffersize") buffer = clampBuffer(num(0, 4096.0f));
        else if (sel == "view") sweep = gramsci::choiceIndex(argc, argv, {"scroll", "sweep"}, 0) == 1;
        else if (sel == "mode") separate = gramsci::choiceIndex(argc, argv, {"mix", "separate"}, 0) == 1;
        else if (sel == "gain") gain = std::max(0.0f, num(0, 1.0f));
        else if (sel == "meter") meter_rms = gramsci::choiceIndex(argc, argv, {"peak", "rms"}, 0) == 1;
        else if (sel == "vu") show_vu = num(0, 1.0f) != 0.0f;
        else if (sel == "readout") show_readout = num(0, 1.0f) != 0.0f;
        else if (sel == "freeze") freeze = num(0, 1.0f) != 0.0f;
        else if (sel == "dbmin") db_min = std::clamp(num(0, -60.0f), -200.0f, -12.0f);
        else if (sel == "decay") decay_dbs = std::max(1.0f, num(0, 30.0f));
        else if (sel == "hold") hold_ms = std::max(0.0f, num(0, 1500.0f));
        else if (sel == "leds") leds = static_cast<int>(std::clamp(num(0, 12.0f), 4.0f, 64.0f));
        else if (sel == "guifps" || sel == "fps") { if (num(0) > 0) setGuiFps(num(0)); }
        else if (sel == "datafps") { data_fps = std::clamp(num(0), 0.0f, 1000.0f); scheduleData(); }
        else if (sel == "fontsize") fontsize = std::max(0.0f, num(0));
        else if (sel == "dark") { setTheme(num(0, 1.0f) != 0.0f); clearThemeName(); }
        else if (sel == "bgcolor" || sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "wavecolor" || sel == "color") c_wave = Color::fromParam(argc, argv, c_wave);
        else if (sel == "textcolor") c_text = Color::fromParam(argc, argv, c_text);
        else if (sel == "bordercolor" || sel == "border") c_border = Color::fromParam(argc, argv, c_border);
        else return false;
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Waveform");
        b.addInt("Window (samples)", "buffer", buffer, 64, static_cast<int>(RING));
        b.addCombo("View", "view", sweep ? 1 : 0, {"scroll", "sweep"});
        b.addCombo("Channels", "mode", separate ? 1 : 0, {"mix", "separate"});
        b.addFloat("Display gain", "gain", gain, 0.0f, 1000.0f);

        b.section("Meter");
        b.addBool("Show meter", "vu", show_vu);
        b.addCombo("Level", "meter", meter_rms ? 1 : 0, {"peak", "rms"});
        b.addBool("dBFS readout", "readout", show_readout);
        b.addInt("LEDs", "leds", leds, 4, 64);
        b.addFloat("Floor (dB)", "dbmin", db_min, -200.0f, -12.0f);
        b.addFloat("Fall (dB/s)", "decay", decay_dbs, 1.0f, 1000.0f);
        b.addFloat("Peak hold (ms)", "hold", hold_ms, 0.0f, 60000.0f);

        b.section("Output and refresh");
        b.addFloat("Level output (per s)", "datafps", data_fps, 0.0f, 1000.0f);
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Waveform", "wavecolor", c_wave.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
        b.addColor("Border", "bordercolor", c_border.toHex().c_str());
        b.addFloat("Font size (0 = auto)", "fontsize", fontsize, 0.0f, 48.0f);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

private:
    static float toDb(float lin) { return lin > 1e-9f ? 20.0f * std::log10(lin) : -200.0f; }
    // clamped as a float: converting an out-of-range value to int is undefined
    static int clampBuffer(float v) { return static_cast<int>(std::clamp(v, 64.0f, static_cast<float>(RING))); }

    void resetMeters() {
        for (size_t c = 0; c < clipped.size(); ++c) {
            clipped[c] = 0;
            hold_db[c] = level[c];
        }
        repaint(gramsci::LAYER_MAIN);
    }

    // GUI clock: read the samples that arrived since the last tick and update the meters
    void process() {
        const double now = clock_getlogicaltime();
        const double dtMs = std::max(0.0, clock_gettimesince(last_t));
        last_t = now;
        const uint64_t w = wpos.load(std::memory_order_acquire);
        uint64_t n = w - rpos;
        if (n > RING / 2) n = RING / 2;      // GUI stalled: look at the most recent samples only
        const uint64_t start = w - n;
        const float fall = decay_dbs * static_cast<float>(dtMs) / 1000.0f;
        for (int c = 0; c < channels; ++c) {
            const auto& r = ring[static_cast<size_t>(c)];
            float pk = 0.0f;
            double ss = 0.0;
            for (uint64_t i = start; i < w; ++i) {
                const float v = r[i & MASK];
                pk = std::max(pk, std::fabs(v));
                ss += static_cast<double>(v) * static_cast<double>(v);
            }
            const float rms = n > 0 ? static_cast<float>(std::sqrt(ss / static_cast<double>(n))) : 0.0f;
            const float inst = toDb(meter_rms ? rms : pk);
            auto& lv = level[static_cast<size_t>(c)];
            lv = std::max(inst, lv - fall);
            if (lv < -200.0f) lv = -200.0f;
            const float pkDb = toDb(pk);
            auto& hd = hold_db[static_cast<size_t>(c)];
            if (pkDb >= hd) { hd = pkDb; hold_t[static_cast<size_t>(c)] = now; }
            else if (clock_gettimesince(hold_t[static_cast<size_t>(c)]) > hold_ms) hd = std::max(lv, hd - fall);
            if (pk >= 0.9999f) clipped[static_cast<size_t>(c)] = 1;
        }
        rpos = w;
    }

    void emitLevels() {
        std::vector<t_atom> a(static_cast<size_t>(channels));
        for (int c = 0; c < channels; ++c) SETFLOAT(&a[static_cast<size_t>(c)], std::max(-200.0f, level[static_cast<size_t>(c)]));
        outletList(0, channels, a.data());
    }

    static void onTick(GrSoundview* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (!self->freeze) {
            self->process();
            self->repaint(gramsci::LAYER_MAIN);
        }
        clock_delay(self->tick_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }
};

extern "C" void setup_gr0x2esoundview_tilde(void) {
    GrSoundview::registerClass("gr.soundview~", true);
}

extern "C" void setup_gr0x2esoundview0x7e(void) {
    setup_gr0x2esoundview_tilde();
}
