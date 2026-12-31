/**
 * @file sonogram.cpp
 * @brief gr.sonogram~ - spectrogram of the audio arriving at the object (C++17, gramsci.hpp)
 *
 * Architecture (same family as gr.soundview~): the audio thread only copies the inputs into rings; a
 * dedicated worker thread computes the FFT frames, resamples the image and rasterizes the pixels; the
 * Pd clock only wakes on visibility/config changes and uploads or blits finished frames without waiting.
 *
 *  - The history keeps ONE COLUMN PER ANALYSIS FRAME and ONE ROW PER FFT BIN (in the displayed range): the
 *    native resolution of the image is the resolution of the analysis. Resizing the object never touches
 *    the history, it only rescales the picture (bilinear when enlarging, area average when shrinking).
 *  - Time: @buffer samples span the width, a frame every @fft / @overlap samples. @view scroll (slides
 *    left, newest at the right) or sweep (a ruler moves left to right over the previous pass, dimmed ahead).
 *  - Frequency axis: @freq lin | log, limited by @fmin / @fmax (Hz).
 *  - Level scale (@scale): db | mag | power | sqrt. 0 dBFS = full-scale sine. @dbmin / @dbmax are the black
 *    and white levels, @gamma bends the curve, @gain adds dB.
 *  - Themes (@theme): viridis magma inferno plasma ice fire rainbow gray; @invert; @smooth 0 = nearest pixels.
 *  - @dcblock 1 removes the DC offset of each frame (a large DC would otherwise leak into the low rows).
 *  - @buffer up to 4 000 000 samples (the history keeps the frames; the ring only holds one FFT window).
 *  - @channels N signal inlets; @mode mix | separate (one image per channel).
 *  - Pixels reach the screen by blitting into our own raster surface (Pd Vanilla) or as a GPU texture
 *    (PlugData, plugdata_gpu.hpp); without either, coloured blocks are drawn with vector primitives.
 *  - Messages: view, mode, freq, scale, range lo hi, dbmin, dbmax, gamma, gain, theme, invert, smooth, fft,
 *    overlap, window, dcblock, buffer, fmin, fmax, axis, freeze, clear, cell, guifps, fontsize, dark, light,
 *    bgcolor, textcolor, bordercolor. The settings also appear in the properties panel. Click or "bang"
 *    clears the history.
 *  - Interface themes (gr_theme.h): @uitheme and [uitheme name( color the frame and the labels only
 *    (@theme remains the color map of the analysis).
 */

#include "gramsci.hpp"
#include "plugdata_gpu.hpp"

#include <array>
#include <condition_variable>
#include <mutex>
#include <thread>

class GrSonogram : public gramsci::Object<GrSonogram> {
public:
    static constexpr uint32_t RING = 1u << 17;
    static constexpr uint32_t MASK = RING - 1;
    static constexpr int MAXBUF = 4000000;     // longest time span (samples); frames are kept in the history, the ring only holds the FFT window

    // --- configuration (Pd thread) ---
    int channels = 1;
    bool separate = false;
    bool sweep = false;
    bool log_freq = false;
    int scale_id = 0;                // 0 db, 1 mag, 2 power, 3 sqrt
    std::string theme = "viridis";
    std::string window = "hann";
    bool invert = false;
    bool smooth = true;
    bool dcblock = false;
    int fft_size = 1024;
    int overlap = 4;
    int buffer = 48000;
    float fmin = 0.0f, fmax = 0.0f;
    float db_lo = -90.0f, db_hi = 0.0f;
    float gamma = 1.0f;
    float gain_db = 0.0f;
    int cell_override = 0;
    bool show_axis = true;
    bool freeze = false;
    float fontsize = 0.0f;
    float sr = 48000.0f;
    bool dark = true;

    gramsci::Color c_bg, c_border, c_text;

    // audio -> worker (ring is allocated once in setup and never resized)
    std::vector<std::vector<float>> ring;
    std::atomic<uint64_t> wpos{0};

    // --- worker thread state & synchronization ---
    struct Cfg {
        int channels = 1;
        bool separate = false;
        bool sweep = false;
        bool log_freq = false;
        int scale_id = 0;
        std::string theme = "viridis";
        std::string window = "hann";
        bool invert = false;
        bool smooth = true;
        bool dcblock = false;
        int fft_size = 1024;
        int overlap = 4;
        int buffer = 48000;
        float fmin = 0.0f, fmax = 0.0f;
        float db_lo = -90.0f, db_hi = 0.0f;
        float gamma = 1.0f;
        float gain_db = 0.0f;
        int cell_override = 0;
        bool show_axis = true;
        bool freeze = false;
        float fontsize = 0.0f;
        float sr = 48000.0f;
        float gui_fps = 24.0f;
        bool dark = true;
        gramsci::Color c_bg, c_border, c_text;
        int obj_w = 260, obj_h = 190;
        int tex_w = 0, tex_h = 0;
        bool active = false;
        bool want_pixels = false;
        bool want_bgra_decor = false;
        uint64_t cfg_gen = 1;
        uint64_t clear_gen = 0;
    };

    struct Frame {
        std::vector<uint8_t> pixels;
        int w = 0, h = 0;
        bool bgra_with_decor = false;
        bool ready = false;
        uint64_t seq = 0;
        uint64_t col_count = 0;
        int frames = 0;
        gramsci::Color lut0;
        // Fallback block-mode snapshot (used only when !want_pixels)
        std::vector<std::vector<uint8_t>> fb_img;
        std::vector<gramsci::Color> fb_lut;
        int fb_rows = 0;
    };

    std::mutex cfg_mu_;
    std::mutex frame_mu_;
    std::condition_variable worker_cv_;
    std::thread worker_;
    bool worker_stop_ = false;
    Cfg cfg_;
    Frame frame_;
    std::atomic<uint64_t> frame_seq_{0};
    uint64_t uploaded_seq_ = 0;

    // --- worker-owned analysis & image buffers ---
    int frames = 0, bins = 0, hop = 1, panels = 1;
    std::vector<std::vector<float>> hist;        // [panel][frame * bins + bin] linear magnitude
    uint64_t col_count = 0;
    uint64_t next_end = 0;
    bool hist_dirty = true;

    int img_rows = 0;
    std::vector<std::vector<uint8_t>> img;       // [panel][frame * img_rows + row] level index 0..255
    std::vector<float> rowlo, rowhi;
    bool img_dirty = true;

    std::vector<float> win, re, im, cosT, sinT;
    std::vector<int> rev;
    float win_norm = 1.0f;

    std::vector<gramsci::Color> lut;
    std::vector<std::array<uint8_t, 4>> lut_bytes;

    // --- Pd thread output path ---
    bool gpu_active = false;                     // PlugData texture upload working (or pixels going to the [pic])
    gramsci::PicSink pic;                        // PlugData: [pic -receive name] behind the object
    t_clock* tick_clock = nullptr;

    ~GrSonogram() {
        stopWorker();           // join worker before releasing PlugData textures or destroying buffers
        gramsci::plugdataRelease(&hdr.pd.te_g);
        stopRenderWorker();     // before the members it draws from are destroyed
        if (tick_clock) clock_free(tick_clock);
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        if (dark) { c_bg = Color(30, 34, 44, 255); c_border = Color(60, 67, 82, 255); c_text = Color(134, 142, 156, 255); }
        else      { c_bg = Color(236, 238, 242, 255); c_border = Color(190, 195, 205, 255); c_text = Color(80, 88, 104, 255); }
    }

    // Interface theme: frame and labels. The image keeps the color map of the analysis.
    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.surface;
        c_border = t.border;
        c_text = gramsci::Color::lerp(t.textDim, t.text, 0.5f);     // small labels: between the two text roles
        pushCfg();
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        channels = std::clamp(static_cast<int>(p.getFloat("channels ch", p.getPositionalFloat(0, 1.0f))), 1, 8);
        separate = p.getString("mode", "mix") == "separate";
        sweep = p.getString("view", "scroll") == "sweep";
        log_freq = p.getString("freq", "lin") == "log";
        setScale(p.getString("scale", "db"));
        pic.set(p.getText("pic", ""));
        theme = p.getString("theme", "viridis");
        window = windowName(p.getString("window", "hann"));
        invert = p.getBool("invert", false);
        smooth = p.getBool("smooth", true);
        dcblock = p.getBool("dcblock dc", false);
        fft_size = fftFrom(p.getFloat("fft", 1024.0f));
        overlap = static_cast<int>(std::clamp(p.getFloat("overlap", 4.0f), 1.0f, 16.0f));
        buffer = bufferFrom(p.getFloat("buffer buffersize", 48000.0f));
        fmin = std::max(0.0f, p.getFloat("fmin", 0.0f));
        fmax = std::max(0.0f, p.getFloat("fmax", 0.0f));
        db_lo = p.getFloat("dbmin", -90.0f);
        db_hi = p.getFloat("dbmax", 0.0f);
        if (db_hi <= db_lo + 1.0f) db_hi = db_lo + 1.0f;
        gamma = std::max(0.1f, p.getFloat("gamma contrast", 1.0f));
        gain_db = p.getFloat("gain", 0.0f);
        cell_override = static_cast<int>(std::clamp(p.getFloat("cell", 0.0f), 0.0f, 64.0f));
        show_axis = p.getBool("axis", true);
        fontsize = p.getFloat("fontsize fs", 0.0f);
        float w = p.getFloat("width w", 260.0f);
        float h = p.getFloat("height h", 190.0f);
        float gfps = p.getFloat("guifps fps", 24.0f);
        setGuiFps(gfps > 0 ? gfps : 24.0f);
        sr = std::max(1.0f, sys_getsr());

        setTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p, "uitheme");
        c_bg = colorArg(p, "bgcolor bg", c_bg);
        c_text = colorArg(p, "textcolor text", c_text);
        c_border = colorArg(p, "bordercolor border", c_border);
        freeze = p.getBool("freeze", false);

        ring.assign(static_cast<size_t>(channels), std::vector<float>(RING, 0.0f));
        tick_clock = clock_new(this, reinterpret_cast<t_method>(&GrSonogram::onTick));
        createSignalInlets(channels);
        setResizable(true, 60, 50, false);
        setSize(w, h);
        pushCfg();
        startWorker();
        clock_delay(tick_clock, 1000.0 / static_cast<double>(guiFps()));
    }

    void onResized(int, int) { pushCfg(); }
    void onVis(bool) { pushCfg(); }

    // -------------------------------------------------------------------- DSP
    void dspInit(float samplerate, int) {
        if (samplerate > 0.0f && samplerate != sr) {
            sr = samplerate;
            pushCfg();
        }
    }

    void performDsp(int n, const float* const* ins, float* const*) {
        const uint64_t w = wpos.load(std::memory_order_relaxed);
        for (int c = 0; c < channels; ++c) {
            float* r = ring[static_cast<size_t>(c)].data();
            const float* in = ins[c];
            for (int i = 0; i < n; ++i) r[(w + static_cast<uint64_t>(i)) & MASK] = in[i];
        }
        wpos.store(w + static_cast<uint64_t>(n), std::memory_order_release);
    }

    // ----------------------------------------------------------------- layout
    struct Layout {
        float pad = 5.0f;
        float axisW = 0.0f;
        float fs = 8.0f;
        float ix = 0, iw = 0;
        float top = 0, panelH = 0, gap = 3.0f;
        int panels = 1;
    };

    Layout layout(const Cfg& c) const {
        Layout L;
        const float W = static_cast<float>(std::max(1, c.obj_w));
        const float H = static_cast<float>(std::max(1, c.obj_h));
        L.pad = std::clamp(std::min(W, H) * 0.035f, 3.0f, 8.0f);
        L.fs = c.fontsize > 0.0f ? c.fontsize : std::clamp(H * 0.045f, 7.0f, 11.0f);
        L.axisW = c.show_axis ? textWidth("20k", L.fs) + 8.0f : 0.0f;
        L.panels = c.separate ? c.channels : 1;
        L.ix = L.pad + L.axisW;
        L.iw = std::max(8.0f, W - L.ix - L.pad);
        L.top = L.pad;
        L.panelH = std::max(8.0f, (H - 2.0f * L.pad - L.gap * (L.panels - 1)) / static_cast<float>(L.panels));
        return L;
    }

    // ------------------------------------------------------------- frequency axis
    static float effFmax(const Cfg& c) { return c.fmax > 0.0f ? std::clamp(c.fmax, 10.0f, c.sr * 0.5f) : c.sr * 0.5f; }
    static float effFmin(const Cfg& c) {
        float lo = c.fmin > 0.0f ? c.fmin : (c.log_freq ? 20.0f : 0.0f);
        if (c.log_freq) lo = std::max(1.0f, lo);      // image rows and axis ticks must share the same origin
        return std::min(lo, effFmax(c) * 0.9f);
    }
    static float freqAt(const Cfg& c, float t) {      // 0 = bottom, 1 = top
        const float lo = effFmin(c), hi = effFmax(c);
        if (c.log_freq) return lo * std::pow(hi / std::max(1.0f, lo), t);
        return lo + (hi - lo) * t;
    }

    // magnitude (0 dBFS = 1) -> 0..1 : scale, levels, gamma
    static float level01(const Cfg& c, float mag) {
        const float m = mag * std::pow(10.0f, c.gain_db / 20.0f);
        float t;
        if (c.scale_id == 0) {
            const float db = m > 1e-9f ? 20.0f * std::log10(m) : -200.0f;
            t = (db - c.db_lo) / (c.db_hi - c.db_lo);
        } else {
            const float hiM = std::pow(10.0f, c.db_hi / 20.0f), loM = std::pow(10.0f, c.db_lo / 20.0f);
            if (c.scale_id == 1)      t = (m - loM) / (hiM - loM);
            else if (c.scale_id == 2) t = (m * m - loM * loM) / (hiM * hiM - loM * loM);
            else                      t = (std::sqrt(m) - std::sqrt(loM)) / (std::sqrt(hiM) - std::sqrt(loM));
        }
        t = std::clamp(t, 0.0f, 1.0f);
        return c.gamma == 1.0f ? t : std::pow(t, 1.0f / c.gamma);
    }

    // ---------------------------------------------------------------- pixels
    struct Taps {
        std::vector<int> off, cnt, idx;
        std::vector<float> w;
    };

    // for every destination coordinate: the source cells that contribute and their weights
    static void makeTaps(int dn, int sn, bool smoothing, Taps& T) {
        T.off.assign(static_cast<size_t>(dn), 0);
        T.cnt.assign(static_cast<size_t>(dn), 0);
        T.idx.clear();
        T.w.clear();
        const float sc = static_cast<float>(sn) / static_cast<float>(dn);
        auto push = [&](int i, float w) { T.idx.push_back(std::clamp(i, 0, sn - 1)); T.w.push_back(w); };
        for (int d = 0; d < dn; ++d) {
            const size_t start = T.idx.size();
            T.off[static_cast<size_t>(d)] = static_cast<int>(start);
            if (sc <= 1.25f) {                                  // enlarging (or about 1:1)
                if (!smoothing) {
                    push(static_cast<int>(std::floor((static_cast<float>(d) + 0.5f) * sc)), 1.0f);
                } else {
                    const float pos = (static_cast<float>(d) + 0.5f) * sc - 0.5f;
                    const int i0 = static_cast<int>(std::floor(pos));
                    const float f = pos - static_cast<float>(i0);
                    push(i0, 1.0f - f);
                    push(i0 + 1, f);
                }
            } else {                                            // shrinking: area average
                const float a = static_cast<float>(d) * sc, b = static_cast<float>(d + 1) * sc;
                float sum = 0.0f;
                for (int i = static_cast<int>(std::floor(a)); i <= static_cast<int>(std::ceil(b)) - 1; ++i) {
                    const float ov = std::min(b, static_cast<float>(i + 1)) - std::max(a, static_cast<float>(i));
                    if (ov <= 0.0f) continue;
                    push(i, ov);
                    sum += ov;
                }
                for (size_t k = start; k < T.w.size(); ++k) T.w[k] /= sum;
            }
            T.cnt[static_cast<size_t>(d)] = static_cast<int>(T.idx.size() - start);
        }
    }

    int storedCol(const Cfg& c, int screenCol) const {
        if (c.sweep) return screenCol;
        return static_cast<int>((col_count % static_cast<uint64_t>(frames) + static_cast<uint64_t>(screenCol)) % static_cast<uint64_t>(frames));
    }

    // ---------------------------------------------------------------- drawing
    static std::string fmtHz(float f) {
        char b[24];
        if (f >= 1000.0f) {
            const float k = f / 1000.0f;
            if (std::fabs(k - std::round(k)) < 0.05f) std::snprintf(b, sizeof(b), "%dk", static_cast<int>(std::round(k)));
            else std::snprintf(b, sizeof(b), "%.1fk", static_cast<double>(k));
        } else {
            std::snprintf(b, sizeof(b), "%d", static_cast<int>(std::round(f)));
        }
        return b;
    }

    static std::vector<float> axisTicks(const Cfg& c, float panelH, float fs) {
        std::vector<float> out;
        const float lo = effFmin(c), hi = effFmax(c);
        if (c.log_freq) {
            static const float cand[] = {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000};
            for (float f : cand) if (f >= lo * 1.05f && f <= hi * 0.98f) out.push_back(f);
        } else {
            static const float steps[] = {100, 200, 250, 500, 1000, 2000, 2500, 5000, 10000};
            const int want = std::max(2, static_cast<int>(panelH / (fs * 3.2f)));
            float step = 10000.0f;
            for (float s : steps) if ((hi - lo) / s <= static_cast<float>(want)) { step = s; break; }
            for (float f = std::ceil(lo / step) * step; f <= hi * 0.995f; f += step) out.push_back(f);
        }
        return out;
    }

    void drawAxis(gramsci::Graphics& g, const Cfg& c, const Layout& L, float py) const {
        if (!c.show_axis || L.panelH < L.fs * 3.0f) return;
        g.setColor(c.c_text);
        const float lo = effFmin(c), hi = effFmax(c);
        for (float f : axisTicks(c, L.panelH, L.fs)) {
            const float t = c.log_freq ? std::log(f / lo) / std::log(hi / lo) : (f - lo) / (hi - lo);
            const float y = py + L.panelH - t * L.panelH;
            g.fillRect(L.ix - 3.0f, y, 3.0f, 1.0f);
            const std::string s = fmtHz(f);
            const float tw = textWidth(s, L.fs);
            const float cy = std::clamp(y, py + L.fs * 0.5f, py + L.panelH - L.fs * 0.5f);
            drawTextCY(g, s, L.ix - 5.0f - tw, cy, tw + 2.0f, L.fs);
        }
    }

    // Fallback without pixels (PlugData without texture upload): coloured blocks sampled from the frame snapshot
    void drawBlocks(gramsci::Graphics& g, const Cfg& c, const Layout& L, const Frame& F, int p, float py) const {
        const float cellPx = c.cell_override > 0 ? static_cast<float>(c.cell_override)
            : std::max(2.0f, std::ceil(std::sqrt(L.iw * L.panelH * static_cast<float>(L.panels) / 3500.0f)));
        const int nc = std::max(4, static_cast<int>(L.iw / cellPx));
        const int nr = std::max(4, static_cast<int>(L.panelH / cellPx));
        const float cw = L.iw / static_cast<float>(nc), ch = L.panelH / static_cast<float>(nr);
        const gramsci::Color base = F.fb_lut[0];
        const auto& I = F.fb_img[static_cast<size_t>(p)];
        const uint64_t head = F.col_count % static_cast<uint64_t>(F.frames);
        g.setColor(base);
        g.fillRect(L.ix, py, L.iw, L.panelH);
        for (int colIdx = 0; colIdx < nc; ++colIdx) {
            const int sc = std::min(F.frames - 1, static_cast<int>((static_cast<float>(colIdx) + 0.5f) * static_cast<float>(F.frames) / static_cast<float>(nc)));
            const int col = c.sweep ? sc : static_cast<int>((head + static_cast<uint64_t>(sc)) % static_cast<uint64_t>(F.frames));
            const bool ahead = c.sweep && static_cast<uint64_t>(sc) >= head;
            for (int r = 0; r < nr; ++r) {
                const int sr_ = std::min(F.fb_rows - 1, static_cast<int>((static_cast<float>(r) + 0.5f) * static_cast<float>(F.fb_rows) / static_cast<float>(nr)));
                const int idx = I[static_cast<size_t>(col) * static_cast<size_t>(F.fb_rows) + static_cast<size_t>(sr_)];
                if (idx <= 0) continue;
                gramsci::Color cc = F.fb_lut[static_cast<size_t>(idx)];
                if (ahead) cc = gramsci::Color::lerp(base, cc, 0.42f);
                g.setColor(cc);
                g.fillRect(L.ix + static_cast<float>(colIdx) * cw, py + L.panelH - static_cast<float>(r + 1) * ch, cw + 0.6f, ch + 0.6f);
            }
        }
    }

    void drawDecor(gramsci::Graphics& g, const Cfg& c, const Layout& L, bool ready, uint64_t f_col_count,
                   int f_frames, const gramsci::Color& lut0) const {
        const float W = static_cast<float>(std::max(1, c.obj_w));
        const float Hh = static_cast<float>(std::max(1, c.obj_h));
        g.setColor(c.c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, Hh - 1.0f, 8.0f, 1.0f);
        for (int p = 0; p < L.panels; ++p) drawAxis(g, c, L, L.top + static_cast<float>(p) * (L.panelH + L.gap));
        if (c.sweep && ready && f_frames > 0) {
            const float rx = L.ix + L.iw * static_cast<float>(f_col_count % static_cast<uint64_t>(f_frames)) / static_cast<float>(f_frames);
            // dark ruler over light maps (e.g. inverted gray), light ruler otherwise
            const bool lightMap = lut0.r * 3 + lut0.g * 6 + lut0.b > 1400;
            g.setColor(lightMap ? gramsci::Color(30, 34, 44, 210) : gramsci::Color(235, 238, 245, 210));
            for (int p = 0; p < L.panels; ++p) {
                const float py = L.top + static_cast<float>(p) * (L.panelH + L.gap);
                g.drawLine(rx, py + 1.0f, rx, py + L.panelH - 1.0f, 1.0f);
            }
        }
    }

    void draw(gramsci::Graphics& g) {
        if (gpu_active) {
            // PlugData 0.9.4+: a repaint may come from a newly created component, which needs the texture again
            if (gramsci::isPlugDataLuaHost()) uploaded_seq_ = 0;
            return;     // the texture carries everything (pixels, border, axis, ruler)
        }
        Cfg c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu_);
            c = cfg_;
        }
        c.obj_w = width();
        c.obj_h = height();
        const Layout L = layout(c);

        std::lock_guard<std::mutex> flk(frame_mu_);
        bool blitted = false;
        if (!isPlugDataBackend() && !frame_.bgra_with_decor && frame_.w == pictureWidth() && frame_.h == pictureHeight() &&
            !frame_.pixels.empty()) {
            blitted = g.blitRGBA(frame_.pixels.data(), frame_.w, frame_.h, 0.0f, 0.0f, true);
        }
        if (!blitted) {
            const float W = static_cast<float>(c.obj_w), Hh = static_cast<float>(c.obj_h);
            g.setColor(c.c_bg);
            g.fillRoundedRect(0, 0, W, Hh, 8.0f);
            if (frame_.ready && !frame_.fb_img.empty() && frame_.fb_lut.size() >= 256 && frame_.frames > 0 &&
                frame_.fb_rows > 0) {
                for (int p = 0; p < L.panels && p < static_cast<int>(frame_.fb_img.size()); ++p)
                    drawBlocks(g, c, L, frame_, p, L.top + static_cast<float>(p) * (L.panelH + L.gap));
            }
        }
        drawDecor(g, c, L, frame_.ready, frame_.col_count, frame_.frames, frame_.lut0);
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float, float, int, int) { pushCfg(true); }

    // --------------------------------------------------------------- messages
    void onBang(int) { pushCfg(true); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "clear" || sel == "reset") { pushCfg(true); return; }
        if (!setParam(sel, argc, argv)) return;
        pushCfg();
    }

    // Shared by messages and the properties panel.
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        auto sym = [&](int i) { return (i < argc && argv[i].a_type == A_SYMBOL) ? std::string(argv[i].a_w.w_symbol->s_name) : std::string(); };
        auto flag = [&]() { return num(0, 1.0f) != 0.0f; };
        if (sel == "pic") {
            const std::string v = gramsci::atomsToText(argc, argv);
            if (v == pic.attr) return false;
            pic.set(v);
            gpu_active = false;
            uploaded_seq_ = 0;
            return true;
        }
        if (sel == "view") {
            sweep = gramsci::choiceIndex(argc, argv, {"scroll", "sweep"}, 0) == 1;
        } else if (sel == "mode") {
            separate = gramsci::choiceIndex(argc, argv, {"mix", "separate"}, 0) == 1;
        } else if (sel == "freq") { log_freq = gramsci::choiceIndex(argc, argv, {"lin", "log"}, 0) == 1; }
        else if (sel == "scale") { scale_id = gramsci::choiceIndex(argc, argv, {"db", "mag", "power", "sqrt"}, 0); }
        else if (sel == "range") { db_lo = num(0, db_lo); db_hi = std::max(num(1, db_hi), db_lo + 1.0f); }
        else if (sel == "dbmin") { db_lo = num(0, db_lo); db_hi = std::max(db_hi, db_lo + 1.0f); }
        else if (sel == "dbmax") { db_hi = std::max(num(0, db_hi), db_lo + 1.0f); }
        else if (sel == "gamma" || sel == "contrast") { gamma = std::max(0.1f, num(0, 1.0f)); }
        else if (sel == "gain") { gain_db = num(0); }
        else if (sel == "theme") {
            if (argc >= 1 && argv[0].a_type == A_FLOAT)
                theme = themeNames()[static_cast<size_t>(std::clamp(num(0), 0.0f, static_cast<float>(themeNames().size() - 1)))];
            else if (!sym(0).empty()) theme = sym(0);
        } else if (sel == "invert") { invert = flag(); }
        else if (sel == "smooth") smooth = flag();
        else if (sel == "dcblock" || sel == "dc") { dcblock = flag(); }
        else if (sel == "fft" || sel == "fftindex") {
            // "fftindex": position in the combo of the properties panel (0 = 256)
            fft_size = sel == "fft" ? fftFrom(num(0, 1024.0f))
                                    : 256 << static_cast<int>(std::clamp(num(0, 2.0f), 0.0f, 5.0f));
        } else if (sel == "overlap") {
            overlap = static_cast<int>(std::clamp(num(0, 4.0f), 1.0f, 16.0f));
        } else if (sel == "window") {
            static const char* const kWin[] = {"hann", "hamming", "blackman", "rect"};
            window = kWin[gramsci::choiceIndex(argc, argv, {"hann", "hamming", "blackman", "rect"}, 0)];
        } else if (sel == "buffer" || sel == "buffersize") {
            buffer = bufferFrom(num(0, 48000.0f));
        } else if (sel == "fmin") { fmin = std::max(0.0f, num(0)); }
        else if (sel == "fmax") { fmax = std::max(0.0f, num(0)); }
        else if (sel == "axis") show_axis = flag();
        else if (sel == "freeze") freeze = flag();
        else if (sel == "cell") cell_override = static_cast<int>(std::clamp(num(0), 0.0f, 64.0f));
        else if (sel == "guifps" || sel == "fps") { if (num(0) > 0) setGuiFps(num(0)); }
        else if (sel == "fontsize") fontsize = std::max(0.0f, num(0));
        else if (sel == "dark") { setTheme(flag()); clearThemeName(); }
        else if (sel == "light") { setTheme(!flag()); clearThemeName(); }
        else if (sel == "bgcolor" || sel == "bg") c_bg = Color::fromParam(argc, argv, c_bg);
        else if (sel == "textcolor") c_text = Color::fromParam(argc, argv, c_text);
        else if (sel == "bordercolor" || sel == "border") c_border = Color::fromParam(argc, argv, c_border);
        else return false;
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Analysis");
        int fftIdx = 0;
        while ((256 << fftIdx) < fft_size) ++fftIdx;
        b.addCombo("FFT size", "fftindex", fftIdx, {"256", "512", "1024", "2048", "4096", "8192"});
        b.addInt("Overlap", "overlap", overlap, 1, 16);
        b.addCombo("Window", "window", window == "hamming" ? 1 : window == "blackman" ? 2 : window == "rect" ? 3 : 0,
                   {"hann", "hamming", "blackman", "rect"});
        b.addInt("Time span (samples)", "buffer", buffer, 1024, MAXBUF);
        b.addBool("Remove DC", "dcblock", dcblock);

        b.section("Display");
        b.addCombo("View", "view", sweep ? 1 : 0, {"scroll", "sweep"});
        b.addCombo("Channels", "mode", separate ? 1 : 0, {"mix", "separate"});
        b.addCombo("Frequency axis", "freq", log_freq ? 1 : 0, {"lin", "log"});
        b.addFloat("Lowest frequency (Hz, 0 = auto)", "fmin", fmin, 0.0f, 192000.0f);
        b.addFloat("Highest frequency (Hz, 0 = auto)", "fmax", fmax, 0.0f, 192000.0f);
        b.addBool("Frequency labels", "axis", show_axis);
        b.addBool("Smooth image", "smooth", smooth);
        b.addBool("Freeze", "freeze", freeze);

        b.section("Level and color");
        b.addCombo("Scale", "scale", scale_id, {"db", "mag", "power", "sqrt"});
        b.addFloat("Black level (dB)", "dbmin", db_lo, -300.0f, 200.0f);
        b.addFloat("White level (dB)", "dbmax", db_hi, -300.0f, 200.0f);
        b.addFloat("Gamma", "gamma", gamma, 0.1f, 20.0f);
        b.addFloat("Gain (dB)", "gain", gain_db, -200.0f, 200.0f);
        int themeIdx = 0;
        for (size_t i = 0; i < themeNames().size(); ++i)
            if (theme == themeNames()[i]) themeIdx = static_cast<int>(i);
        b.addCombo("Color map", "theme", themeIdx, themeNames());
        b.addBool("Invert map", "invert", invert);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
        b.addColor("Border", "bordercolor", c_border.toHex().c_str());
        b.addFloat("Font size (0 = auto)", "fontsize", fontsize, 0.0f, 48.0f);
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);
        b.addInt("Block size without texture (0 = auto)", "cell", cell_override, 0, 64);

        b.section("plugdata");
        b.addText("pic receive name", "pic", pic.attr.c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) pushCfg();
    }

private:
    static int pow2(int n) {
        int p = 256;
        while (p < n && p < 8192) p <<= 1;
        return p;
    }
    // clamped as floats: converting an out-of-range value to int is undefined
    static int fftFrom(float v) { return pow2(static_cast<int>(std::clamp(v, 256.0f, 8192.0f))); }
    static int bufferFrom(float v) { return static_cast<int>(std::clamp(v, 1024.0f, static_cast<float>(MAXBUF))); }
    static std::string windowName(const std::string& v) {
        return (v == "hamming" || v == "blackman" || v == "rect") ? v : "hann";
    }
    static const std::vector<const char*>& themeNames() {
        static const std::vector<const char*> names = {"viridis", "magma", "inferno", "plasma", "ice", "fire", "rainbow", "gray"};
        return names;
    }

    void setScale(const std::string& v) {
        scale_id = v == "mag" ? 1 : v == "power" ? 2 : v == "sqrt" ? 3 : 0;
    }

    // --------------------------------------------------------- Pd -> worker cfg
    struct TargetInfo {
        bool active = false;
        bool want_pixels = false;
        bool want_bgra_decor = false;
        int tex_w = 0, tex_h = 0;
    };

    TargetInfo probeTarget() {
        TargetInfo info;
        if (!isPlugDataBackend()) {
            info.active = canvas() && glist_isvisible(canvas()) && gobj_shouldvis(&hdr.pd.te_g, canvas());
            info.want_pixels = true;
            info.want_bgra_decor = false;
            info.tex_w = pictureWidth();        // follows the zoom of the window
            info.tex_h = pictureHeight();
            return info;
        }
        if (pic.active()) {
            info.active = true;
            info.want_pixels = true;
            info.want_bgra_decor = true;
            info.tex_w = width();
            info.tex_h = height();
            return info;
        }
        if (gramsci::plugdataGpuEnabled()) {
            if (!hdr.drawCallback()) {
                info.active = false;
                return info;
            }
            int tw = 0, th = 0;
            if (gramsci::plugdataTextureSize(&hdr.pd.te_g, &tw, &th)) {
                info.active = true;
                info.want_pixels = true;
                info.want_bgra_decor = true;
                info.tex_w = tw;
                info.tex_h = th;
            } else if (!gramsci::isPlugDataLuaHost()) {
                info.active = true;
                info.want_pixels = true;
                info.want_bgra_decor = true;
                info.tex_w = width();
                info.tex_h = height();
            }
            return info;
        }
        // PlugData block fallback
        info.active = hdr.drawCallback() != nullptr;
        info.want_pixels = false;
        info.want_bgra_decor = false;
        info.tex_w = width();
        info.tex_h = height();
        return info;
    }

    void fillCfg(Cfg& dst, const TargetInfo& t) const {
        dst.channels = channels;
        dst.separate = separate;
        dst.sweep = sweep;
        dst.log_freq = log_freq;
        dst.scale_id = scale_id;
        dst.theme = theme;
        dst.window = window;
        dst.invert = invert;
        dst.smooth = smooth;
        dst.dcblock = dcblock;
        dst.fft_size = fft_size;
        dst.overlap = overlap;
        dst.buffer = buffer;
        dst.fmin = fmin;
        dst.fmax = fmax;
        dst.db_lo = db_lo;
        dst.db_hi = db_hi;
        dst.gamma = gamma;
        dst.gain_db = gain_db;
        dst.cell_override = cell_override;
        dst.show_axis = show_axis;
        dst.freeze = freeze;
        dst.fontsize = fontsize;
        dst.sr = sr;
        dst.gui_fps = guiFps();
        dst.dark = dark;
        dst.c_bg = c_bg;
        dst.c_border = c_border;
        dst.c_text = c_text;
        dst.obj_w = width();
        dst.obj_h = height();
        dst.active = t.active;
        dst.want_pixels = t.want_pixels;
        dst.want_bgra_decor = t.want_bgra_decor;
        dst.tex_w = t.tex_w;
        dst.tex_h = t.tex_h;
    }

    void pushCfg(bool bumpClear = false) {
        const TargetInfo t = probeTarget();
        {
            std::lock_guard<std::mutex> lk(cfg_mu_);
            fillCfg(cfg_, t);
            ++cfg_.cfg_gen;
            if (bumpClear) ++cfg_.clear_gen;
        }
        worker_cv_.notify_one();
    }

    void startWorker() {
        worker_ = std::thread([this] { workerLoop(); });
    }

    void stopWorker() {
        {
            std::lock_guard<std::mutex> lk(cfg_mu_);
            worker_stop_ = true;
        }
        worker_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    // ----------------------------------------------------------------- colours
    static gramsci::Color stopColor(const std::vector<std::array<int, 3>>& st, float t) {
        t = std::clamp(t, 0.0f, 1.0f) * static_cast<float>(st.size() - 1);
        const size_t i = std::min(static_cast<size_t>(t), st.size() - 2);
        const float f = t - static_cast<float>(i);
        auto mix = [&](size_t k) { return static_cast<uint8_t>(static_cast<float>(st[i][k]) + static_cast<float>(st[i + 1][k] - st[i][k]) * f); };
        return gramsci::Color(mix(0), mix(1), mix(2), 255);
    }

    void buildLut(const std::string& name, bool inv, bool bgra) {
        std::vector<std::array<int, 3>> st;
        if (name == "magma")         st = {{0, 0, 4}, {40, 17, 89}, {110, 31, 129}, {182, 54, 121}, {241, 96, 93}, {254, 159, 109}, {252, 253, 191}};
        else if (name == "inferno")  st = {{0, 0, 4}, {40, 11, 84}, {101, 21, 110}, {159, 42, 99}, {212, 72, 66}, {245, 125, 21}, {250, 193, 39}, {252, 255, 164}};
        else if (name == "plasma")   st = {{13, 8, 135}, {84, 2, 163}, {139, 10, 165}, {185, 50, 137}, {219, 92, 104}, {244, 136, 73}, {254, 188, 43}, {240, 249, 33}};
        else if (name == "ice")      st = {{4, 6, 20}, {18, 40, 96}, {30, 100, 170}, {70, 170, 220}, {170, 225, 245}, {255, 255, 255}};
        else if (name == "fire")     st = {{0, 0, 0}, {60, 0, 0}, {160, 20, 0}, {235, 90, 0}, {255, 190, 30}, {255, 255, 200}};
        else if (name == "rainbow")  st = {{20, 0, 40}, {40, 40, 200}, {0, 170, 230}, {0, 200, 90}, {230, 220, 0}, {240, 110, 0}, {230, 20, 20}};
        else if (name == "gray")     st = {{0, 0, 0}, {255, 255, 255}};
        else                         st = {{68, 1, 84}, {65, 68, 135}, {42, 120, 142}, {34, 168, 132}, {122, 209, 81}, {253, 231, 37}};
        lut.resize(256);
        lut_bytes.resize(256);
        for (int i = 0; i < 256; ++i) {
            const gramsci::Color c = stopColor(st, static_cast<float>(inv ? 255 - i : i) / 255.0f);
            lut[static_cast<size_t>(i)] = c;
            lut_bytes[static_cast<size_t>(i)] = bgra ? std::array<uint8_t, 4>{c.b, c.g, c.r, 255}
                                                     : std::array<uint8_t, 4>{c.r, c.g, c.b, 255};
        }
    }

    // -------------------------------------------------------------- FFT (worker)
    void makeWindow(const Cfg& c) {
        const int N = c.fft_size;
        win.assign(static_cast<size_t>(N), 1.0f);
        double sum = 0.0;
        for (int i = 0; i < N; ++i) {
            const double x = static_cast<double>(i) / static_cast<double>(N);
            double v;
            if (c.window == "hamming")       v = 0.54 - 0.46 * std::cos(2.0 * M_PI * x);
            else if (c.window == "blackman") v = 0.42 - 0.5 * std::cos(2.0 * M_PI * x) + 0.08 * std::cos(4.0 * M_PI * x);
            else if (c.window == "rect")     v = 1.0;
            else                             v = 0.5 - 0.5 * std::cos(2.0 * M_PI * x);   // hann
            win[static_cast<size_t>(i)] = static_cast<float>(v);
            sum += v;
        }
        win_norm = static_cast<float>(2.0 / std::max(1.0, sum));
        re.assign(static_cast<size_t>(N), 0.0f);
        im.assign(static_cast<size_t>(N), 0.0f);
        cosT.resize(static_cast<size_t>(N / 2));
        sinT.resize(static_cast<size_t>(N / 2));
        for (int k = 0; k < N / 2; ++k) {
            cosT[static_cast<size_t>(k)] = static_cast<float>(std::cos(2.0 * M_PI * k / N));
            sinT[static_cast<size_t>(k)] = static_cast<float>(-std::sin(2.0 * M_PI * k / N));
        }
        rev.assign(static_cast<size_t>(N), 0);
        int bits = 0;
        while ((1 << bits) < N) ++bits;
        for (int i = 0; i < N; ++i) {
            int r = 0;
            for (int b = 0; b < bits; ++b) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            rev[static_cast<size_t>(i)] = r;
        }
        hist_dirty = true;
    }

    void fft(int N) {
        for (int i = 0; i < N; ++i) {
            const int j = rev[static_cast<size_t>(i)];
            if (j > i) { std::swap(re[static_cast<size_t>(i)], re[static_cast<size_t>(j)]); std::swap(im[static_cast<size_t>(i)], im[static_cast<size_t>(j)]); }
        }
        for (int len = 2; len <= N; len <<= 1) {
            const int half = len / 2, stride = N / len;
            for (int i = 0; i < N; i += len) {
                for (int k = 0; k < half; ++k) {
                    const float wr = cosT[static_cast<size_t>(k * stride)], wi = sinT[static_cast<size_t>(k * stride)];
                    const size_t a = static_cast<size_t>(i + k), b = static_cast<size_t>(i + k + half);
                    const float tr = re[b] * wr - im[b] * wi, ti = re[b] * wi + im[b] * wr;
                    re[b] = re[a] - tr; im[b] = im[a] - ti;
                    re[a] += tr; im[a] += ti;
                }
            }
        }
    }

    // ---------------------------------------------------------------- history (worker)
    void configureHistory(const Cfg& c) {
        bins = c.fft_size / 2 + 1;
        hop = std::max(1, c.fft_size / c.overlap);
        frames = std::clamp(c.buffer / hop, 32, 2048);
        const int maxCells = 1500000;
        if (frames * bins > maxCells) frames = std::max(32, maxCells / bins);
        hop = std::max(hop, c.buffer / frames);
        panels = c.separate ? c.channels : 1;
        hist.assign(static_cast<size_t>(panels), std::vector<float>(static_cast<size_t>(frames) * static_cast<size_t>(bins), 0.0f));
        col_count = 0;
        next_end = wpos.load(std::memory_order_acquire);
        hist_dirty = false;
        img_dirty = true;
    }

    void rebuildImage(const Cfg& c) {
        const float lo = effFmin(c), hi = effFmax(c);
        const int nb = static_cast<int>((hi - lo) * static_cast<float>(c.fft_size) / c.sr) + 1;
        img_rows = std::clamp(nb, 16, 2048);
        rowlo.assign(static_cast<size_t>(img_rows), 0.0f);
        rowhi.assign(static_cast<size_t>(img_rows), 0.0f);
        for (int r = 0; r < img_rows; ++r) {
            rowlo[static_cast<size_t>(r)] = freqAt(c, static_cast<float>(r) / static_cast<float>(img_rows)) * static_cast<float>(c.fft_size) / c.sr;
            rowhi[static_cast<size_t>(r)] = freqAt(c, static_cast<float>(r + 1) / static_cast<float>(img_rows)) * static_cast<float>(c.fft_size) / c.sr;
        }
        img.assign(static_cast<size_t>(panels), std::vector<uint8_t>(static_cast<size_t>(frames) * static_cast<size_t>(img_rows), 0));
        for (int p = 0; p < panels; ++p)
            for (int col = 0; col < frames; ++col) imageColumn(c, p, col);
        img_dirty = false;
    }

    void imageColumn(const Cfg& c, int p, int col) {
        const float* m = &hist[static_cast<size_t>(p)][static_cast<size_t>(col) * static_cast<size_t>(bins)];
        uint8_t* o = &img[static_cast<size_t>(p)][static_cast<size_t>(col) * static_cast<size_t>(img_rows)];
        const int nb = bins - 1;
        auto mag = [&](int b) { return m[std::clamp(b, 0, nb)]; };
        for (int r = 0; r < img_rows; ++r) {
            const float b0 = rowlo[static_cast<size_t>(r)], b1 = rowhi[static_cast<size_t>(r)];
            float v;
            if (b1 - b0 < 1.0f) {                          // narrower than a bin: interpolate
                const float ctr = 0.5f * (b0 + b1);
                const int i0 = static_cast<int>(std::floor(ctr));
                const float f = ctr - static_cast<float>(i0);
                v = mag(i0) * (1.0f - f) + mag(i0 + 1) * f;
            } else {                                       // several bins: the strongest
                v = 0.0f;
                for (int b = static_cast<int>(std::ceil(b0)); b <= static_cast<int>(std::floor(b1)); ++b) v = std::max(v, mag(b));
            }
            o[r] = static_cast<uint8_t>(level01(c, v) * 255.0f + 0.5f);
        }
    }

    void computeColumn(const Cfg& c, int panel, int64_t end, int col) {
        const int N = c.fft_size;
        const int64_t start = end - N;
        for (int i = 0; i < N; ++i) {
            const int64_t idx = start + i;
            float v = 0.0f;
            if (idx >= 0) {
                const uint64_t k = static_cast<uint64_t>(idx) & MASK;
                if (c.separate) v = ring[static_cast<size_t>(panel)][k];
                else {
                    for (int ch = 0; ch < c.channels; ++ch) v += ring[static_cast<size_t>(ch)][k];
                    v /= static_cast<float>(c.channels);
                }
            }
            re[static_cast<size_t>(i)] = v;
            im[static_cast<size_t>(i)] = 0.0f;
        }
        float mean = 0.0f;
        if (c.dcblock) {                                   // remove the DC offset of this frame (no leakage into the low rows)
            for (int i = 0; i < N; ++i) mean += re[static_cast<size_t>(i)];
            mean /= static_cast<float>(N);
        }
        for (int i = 0; i < N; ++i) re[static_cast<size_t>(i)] = (re[static_cast<size_t>(i)] - mean) * win[static_cast<size_t>(i)];
        fft(N);
        float* m = &hist[static_cast<size_t>(panel)][static_cast<size_t>(col) * static_cast<size_t>(bins)];
        for (int b = 0; b < bins; ++b)
            m[b] = std::sqrt(re[static_cast<size_t>(b)] * re[static_cast<size_t>(b)] + im[static_cast<size_t>(b)] * im[static_cast<size_t>(b)]) * win_norm;
    }

    void clearHistory() {
        for (auto& h : hist) std::fill(h.begin(), h.end(), 0.0f);
        for (auto& i : img) std::fill(i.begin(), i.end(), static_cast<uint8_t>(0));
        col_count = 0;
        next_end = wpos.load(std::memory_order_acquire);
    }

    // returns true when new frames were produced
    bool process(const Cfg& c) {
        const int wantPanels = c.separate ? c.channels : 1;
        if (hist_dirty || hist.empty() || static_cast<int>(hist.size()) != wantPanels) configureHistory(c);
        if (img_dirty || img.empty()) rebuildImage(c);
        const uint64_t w = wpos.load(std::memory_order_acquire);
        // GUI stalled (or DSP restarted): do not try to catch up on more than a screen of columns, nor on
        // samples the ring has already overwritten
        const uint64_t maxLag = std::min(static_cast<uint64_t>(hop) * static_cast<uint64_t>(frames),
                                         static_cast<uint64_t>(RING) - static_cast<uint64_t>(c.fft_size));
        if (w > next_end && w - next_end > maxLag) next_end = w - maxLag;
        if (w < next_end) next_end = w;
        int made = 0;
        while (next_end + static_cast<uint64_t>(hop) <= w && made < 96) {
            next_end += static_cast<uint64_t>(hop);
            const int col = static_cast<int>(col_count % static_cast<uint64_t>(frames));
            for (int p = 0; p < panels; ++p) {
                computeColumn(c, p, static_cast<int64_t>(next_end), col);
                imageColumn(c, p, col);
            }
            ++col_count;
            ++made;
        }
        return made > 0;
    }

    // ------------------------------------------------------------- worker loop
    struct BgKey {
        int tex_w = 0, tex_h = 0, obj_w = 0, obj_h = 0;
        bool bgra = false, show_axis = false, log_freq = false, separate = false;
        int channels = 0;
        float fmin = 0, fmax = 0, sr = 0, fontsize = 0;
        uint32_t bg = 0, border = 0, text = 0;
        static uint32_t packColor(const gramsci::Color& c) {
            return (static_cast<uint32_t>(c.r) << 24) | (static_cast<uint32_t>(c.g) << 16) |
                   (static_cast<uint32_t>(c.b) << 8) | static_cast<uint32_t>(c.a);
        }
        static BgKey from(const Cfg& c) {
            return {c.tex_w, c.tex_h, c.obj_w, c.obj_h, c.want_bgra_decor, c.show_axis, c.log_freq, c.separate,
                    c.channels, c.fmin, c.fmax, c.sr, c.fontsize,
                    packColor(c.c_bg), packColor(c.c_border), packColor(c.c_text)};
        }
        bool operator==(const BgKey& o) const {
            return tex_w == o.tex_w && tex_h == o.tex_h && obj_w == o.obj_w && obj_h == o.obj_h &&
                   bgra == o.bgra && show_axis == o.show_axis && log_freq == o.log_freq && separate == o.separate &&
                   channels == o.channels && fmin == o.fmin && fmax == o.fmax && sr == o.sr &&
                   fontsize == o.fontsize && bg == o.bg && border == o.border && text == o.text;
        }
    };

    void buildBgCache(const Cfg& c, std::vector<uint8_t>& out) const {
        const int outW = c.tex_w, outH = c.tex_h;
        gramsci::RasterSurface surf(outW, outH);
        surf.clearTransparent();
        const float W = static_cast<float>(std::max(1, c.obj_w));
        const float H = static_cast<float>(std::max(1, c.obj_h));
        const float kx = static_cast<float>(outW) / W, ky = static_cast<float>(outH) / H;

        // Rounded card background (pixels outside the corners stay fully transparent)
        uint8_t* spx = surf.pixels().data();
        const float R = 8.0f * std::min(kx, ky);
        for (int y = 0; y < outH; ++y) {
            const float cy = y < R ? R : (y > outH - 1 - R ? outH - 1 - R : static_cast<float>(y));
            const float dy = static_cast<float>(y) - cy;
            for (int x = 0; x < outW; ++x) {
                const float cx = x < R ? R : (x > outW - 1 - R ? outW - 1 - R : static_cast<float>(x));
                const float dx = static_cast<float>(x) - cx;
                if (dx * dx + dy * dy > R * R) continue;
                const size_t o = (static_cast<size_t>(y) * static_cast<size_t>(outW) + static_cast<size_t>(x)) * 4u;
                spx[o] = c.c_bg.r; spx[o + 1] = c.c_bg.g; spx[o + 2] = c.c_bg.b; spx[o + 3] = 255;
            }
        }

        if (c.want_bgra_decor) {
            const Layout L = layout(c);
            gramsci::Graphics g(&surf, const_cast<GrSonogram*>(this), 1, nullptr);
            g.scale(kx, ky);
            g.setColor(c.c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 8.0f, 1.0f);
            for (int p = 0; p < L.panels; ++p) drawAxis(g, c, L, L.top + static_cast<float>(p) * (L.panelH + L.gap));
        }

        out = std::move(surf.pixels());
        if (c.want_bgra_decor) {
            for (size_t i = 0; i + 3 < out.size(); i += 4) std::swap(out[i], out[i + 2]);
        }
    }

    void paintPanels(const Cfg& c, std::vector<uint8_t>& out, Taps& tx, Taps& ty,
                     int& cachedW, int& cachedH, int& cachedFrames, int& cachedRows, bool& cachedSmooth,
                     std::vector<float>& vrow) const {
        if (frames <= 0 || img_rows <= 0 || lut.size() < 256) return;
        const int outW = c.tex_w, outH = c.tex_h;
        const float W = static_cast<float>(std::max(1, c.obj_w));
        const float H = static_cast<float>(std::max(1, c.obj_h));
        const float kx = static_cast<float>(outW) / W, ky = static_cast<float>(outH) / H;
        const Layout L = layout(c);
        const uint64_t head = col_count % static_cast<uint64_t>(frames);
        const gramsci::Color base = lut[0];

        const int x0 = static_cast<int>(std::round(L.ix * kx));
        const int w = std::max(2, static_cast<int>(std::round(L.iw * kx)));
        const int h = std::max(2, static_cast<int>(std::round(L.panelH * ky)));
        if (w != cachedW || h != cachedH || frames != cachedFrames || img_rows != cachedRows || c.smooth != cachedSmooth) {
            makeTaps(w, frames, c.smooth, tx);
            makeTaps(h, img_rows, c.smooth, ty);
            cachedW = w; cachedH = h; cachedFrames = frames; cachedRows = img_rows; cachedSmooth = c.smooth;
        }
        vrow.resize(static_cast<size_t>(frames));

        const int dxStart = std::max(0, -x0), dxEnd = std::min(w, outW - x0);
        const float sweepScale = static_cast<float>(frames) / static_cast<float>(w);

        for (int p = 0; p < L.panels && p < static_cast<int>(img.size()); ++p) {
            const int y0 = static_cast<int>(std::round((L.top + static_cast<float>(p) * (L.panelH + L.gap)) * ky));
            const auto& I = img[static_cast<size_t>(p)];
            for (int dy = 0; dy < h; ++dy) {
                const int yy = y0 + dy;
                if (yy < 0 || yy >= outH) continue;
                const size_t tyi = static_cast<size_t>(h - 1 - dy);      // row 0 of the image is the bottom
                const int cntY = ty.cnt[tyi];
                const int offY = ty.off[tyi];
                for (int sc = 0; sc < frames; ++sc) {
                    const uint8_t* col = &I[static_cast<size_t>(storedCol(c, sc)) * static_cast<size_t>(img_rows)];
                    float accY = 0.0f;
                    for (int b = 0; b < cntY; ++b) {
                        const size_t tb = static_cast<size_t>(offY + b);
                        accY += ty.w[tb] * static_cast<float>(col[ty.idx[tb]]);
                    }
                    vrow[static_cast<size_t>(sc)] = accY;
                }
                uint8_t* dstRow = out.data() + static_cast<size_t>(yy) * static_cast<size_t>(outW) * 4u;
                for (int dx = dxStart; dx < dxEnd; ++dx) {
                    const size_t txi = static_cast<size_t>(dx);
                    const int cntX = tx.cnt[txi];
                    const int offX = tx.off[txi];
                    float acc = 0.0f;
                    for (int a = 0; a < cntX; ++a) {
                        const size_t ta = static_cast<size_t>(offX + a);
                        acc += tx.w[ta] * vrow[static_cast<size_t>(tx.idx[ta])];
                    }
                    uint8_t* dst = dstRow + static_cast<size_t>(x0 + dx) * 4u;
                    const bool ahead = c.sweep &&
                        static_cast<uint64_t>((static_cast<float>(dx) + 0.5f) * sweepScale) >= head;
                    if (!ahead) {
                        const int li = std::clamp(static_cast<int>(acc + 0.5f), 0, 255);
                        std::memcpy(dst, lut_bytes[static_cast<size_t>(li)].data(), 4);
                    } else {
                        const int i0 = std::clamp(static_cast<int>(acc), 0, 255);
                        const int i1 = std::min(i0 + 1, 255);
                        const float f = std::max(0.0f, acc - static_cast<float>(i0));
                        const gramsci::Color col = gramsci::Color::lerp(base, gramsci::Color::lerp(lut[static_cast<size_t>(i0)], lut[static_cast<size_t>(i1)], f), 0.42f);
                        dst[0] = c.want_bgra_decor ? col.b : col.r;
                        dst[1] = col.g;
                        dst[2] = c.want_bgra_decor ? col.r : col.b;
                        dst[3] = 255;
                    }
                }
            }
        }

        // Sweep ruler baked into the GPU/pic texture (Vanilla draws it in drawDecor)
        if (c.want_bgra_decor && c.sweep) {
            const float rxF = L.ix * kx + static_cast<float>(w) * static_cast<float>(head) / static_cast<float>(frames);
            const int rx = std::clamp(static_cast<int>(std::round(rxF)), std::max(0, x0), std::min(outW - 1, x0 + w - 1));
            const bool lightMap = base.r * 3 + base.g * 6 + base.b > 1400;
            const uint8_t rr = lightMap ? 30 : 235, rg = lightMap ? 34 : 238, rb = lightMap ? 44 : 245;
            const uint32_t a = 210, invA = 255 - a;
            for (int p = 0; p < L.panels; ++p) {
                const int y0 = static_cast<int>(std::round((L.top + static_cast<float>(p) * (L.panelH + L.gap)) * ky));
                const int ya = std::max(0, y0 + static_cast<int>(std::round(ky)));
                const int yb = std::min(outH, y0 + h - static_cast<int>(std::round(ky)));
                for (int yy = ya; yy < yb; ++yy) {
                    uint8_t* dst = out.data() + (static_cast<size_t>(yy) * static_cast<size_t>(outW) + static_cast<size_t>(rx)) * 4u;
                    dst[0] = static_cast<uint8_t>((rb * a + dst[0] * invA) / 255);
                    dst[1] = static_cast<uint8_t>((rg * a + dst[1] * invA) / 255);
                    dst[2] = static_cast<uint8_t>((rr * a + dst[2] * invA) / 255);
                    dst[3] = 255;
                }
            }
        }
    }

    void workerLoop() {
        Cfg cur{};
        cur.cfg_gen = 0;
        bool hasCur = false;
        bool pixelsDirty = true;
        BgKey bgKey{};
        std::vector<uint8_t> bgCache;
        std::vector<uint8_t> workPx;
        Taps tx, ty;
        int cachedW = 0, cachedH = 0, cachedFrames = 0, cachedRows = 0;
        bool cachedSmooth = true;
        std::vector<float> vrow;

        while (true) {
            Cfg c;
            {
                std::unique_lock<std::mutex> lk(cfg_mu_);
                if (!cfg_.active) {
                    worker_cv_.wait(lk, [&] { return worker_stop_ || cfg_.active; });
                } else if (cfg_.freeze) {
                    worker_cv_.wait(lk, [&] {
                        return worker_stop_ || !cfg_.active || cfg_.cfg_gen != cur.cfg_gen ||
                               cfg_.clear_gen != cur.clear_gen;
                    });
                } else {
                    const int ms = std::max(8, static_cast<int>(1000.0f / std::max(1.0f, cfg_.gui_fps)));
                    worker_cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] {
                        return worker_stop_ || !cfg_.active || cfg_.cfg_gen != cur.cfg_gen ||
                               cfg_.clear_gen != cur.clear_gen;
                    });
                }
                if (worker_stop_) break;
                if (!cfg_.active) continue;
                c = cfg_;
            }

            if (!hasCur || c.fft_size != cur.fft_size || c.window != cur.window) makeWindow(c);
            if (!hasCur || c.overlap != cur.overlap || c.buffer != cur.buffer || c.separate != cur.separate)
                hist_dirty = true;
            if (hasCur && (c.sweep != cur.sweep || c.dcblock != cur.dcblock || c.clear_gen != cur.clear_gen)) {
                clearHistory();
                pixelsDirty = true;
            }
            if (!hasCur || c.log_freq != cur.log_freq || c.scale_id != cur.scale_id || c.fmin != cur.fmin ||
                c.fmax != cur.fmax || c.db_lo != cur.db_lo || c.db_hi != cur.db_hi || c.gamma != cur.gamma ||
                c.gain_db != cur.gain_db || c.sr != cur.sr)
                img_dirty = true;
            if (!hasCur || c.theme != cur.theme || c.invert != cur.invert ||
                c.want_bgra_decor != cur.want_bgra_decor || lut.empty()) {
                buildLut(c.theme, c.invert, c.want_bgra_decor);
                pixelsDirty = true;
            }
            if (!hasCur || c.cfg_gen != cur.cfg_gen) pixelsDirty = true;
            cur = c;
            hasCur = true;

            if (!c.freeze) {
                if (process(c)) pixelsDirty = true;
            } else if (img_dirty && !hist_dirty && !hist.empty()) {
                rebuildImage(c);
                pixelsDirty = true;
            }

            if (!pixelsDirty) continue;

            if (c.want_pixels && c.tex_w > 0 && c.tex_h > 0) {
                const BgKey key = BgKey::from(c);
                if (!(key == bgKey) || bgCache.size() != static_cast<size_t>(c.tex_w) * static_cast<size_t>(c.tex_h) * 4u) {
                    buildBgCache(c, bgCache);
                    bgKey = key;
                }
                workPx = bgCache;
                paintPanels(c, workPx, tx, ty, cachedW, cachedH, cachedFrames, cachedRows, cachedSmooth, vrow);
                std::lock_guard<std::mutex> flk(frame_mu_);
                frame_.pixels.swap(workPx);
                frame_.w = c.tex_w;
                frame_.h = c.tex_h;
                frame_.bgra_with_decor = c.want_bgra_decor;
                frame_.ready = frames > 0 && img_rows > 0 && !img.empty();
                frame_.col_count = col_count;
                frame_.frames = frames;
                frame_.lut0 = lut.empty() ? gramsci::Color() : lut[0];
                ++frame_.seq;
                frame_seq_.store(frame_.seq, std::memory_order_release);
            } else {
                std::lock_guard<std::mutex> flk(frame_mu_);
                frame_.bgra_with_decor = false;
                frame_.fb_img = img;
                frame_.fb_lut = lut;
                frame_.fb_rows = img_rows;
                frame_.ready = frames > 0 && img_rows > 0 && !img.empty() && lut.size() >= 256;
                frame_.col_count = col_count;
                frame_.frames = frames;
                frame_.lut0 = lut.empty() ? gramsci::Color() : lut[0];
                ++frame_.seq;
                frame_seq_.store(frame_.seq, std::memory_order_release);
            }
            pixelsDirty = false;
        }
    }

    // --------------------------------------------------------- Pd clock tick
    static void onTick(GrSonogram* self) {
        const TargetInfo t = self->probeTarget();
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(self->cfg_mu_);
            if (t.active != self->cfg_.active || t.want_pixels != self->cfg_.want_pixels ||
                t.want_bgra_decor != self->cfg_.want_bgra_decor || t.tex_w != self->cfg_.tex_w ||
                t.tex_h != self->cfg_.tex_h || self->width() != self->cfg_.obj_w ||
                self->height() != self->cfg_.obj_h) {
                self->fillCfg(self->cfg_, t);
                ++self->cfg_.cfg_gen;
                changed = true;
            }
        }
        if (changed) self->worker_cv_.notify_one();

        if (t.active) {
            const uint64_t seq = self->frame_seq_.load(std::memory_order_acquire);
            if (seq != 0 && seq != self->uploaded_seq_) {
                if (t.want_bgra_decor) {
                    std::unique_lock<std::mutex> flk(self->frame_mu_, std::try_to_lock);
                    if (flk.owns_lock() && self->frame_.bgra_with_decor && self->frame_.w == t.tex_w &&
                        self->frame_.h == t.tex_h && !self->frame_.pixels.empty()) {
                        const bool viaPic = self->pic.active();
                        const bool ok = viaPic
                            ? self->sendPicture(self->pic, self->frame_.pixels.data(), t.tex_w, t.tex_h)
                            : gramsci::plugdataUploadBGRA(&self->hdr.pd.te_g, self->frame_.pixels.data(), t.tex_w, t.tex_h);
                        if (ok) self->uploaded_seq_ = self->frame_.seq;
                        if (ok != self->gpu_active) {
                            self->gpu_active = ok;
                            self->repaint(gramsci::LAYER_ALL);
                        }
                    }
                } else {
                    self->uploaded_seq_ = seq;
                    if (self->gpu_active) {
                        self->gpu_active = false;
                        self->repaint(gramsci::LAYER_ALL);
                    } else {
                        self->repaint(gramsci::LAYER_MAIN);
                    }
                }
            }
        }
        clock_delay(self->tick_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }
};

extern "C" void setup_gr0x2esonogram_tilde(void) {
    GrSonogram::registerClass("gr.sonogram~", true);
}

extern "C" void setup_gr0x2esonogram0x7e(void) {
    setup_gr0x2esonogram_tilde();
}
