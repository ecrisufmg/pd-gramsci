/**
 * @file audio_io.cpp
 * @brief gr.adc~ and gr.dac~ - the sound card inputs and outputs, as mixer strips with mute, meters and faders
 *
 * One source compiled twice (GR_DAC builds gr.dac~).
 *
 * [gr.adc~ 1 2]: one signal outlet per argument, fed by that hardware input (default 1 2), like [adc~].
 * With @mc 1, a single multichannel outlet carries them.
 * [gr.dac~ 1 2]: one signal inlet per argument, sent to that hardware output (default 1 2), like [dac~]. The
 * channels of a multichannel signal go to consecutive outputs, from the one given to its inlet.
 * Hardware channels count from 1. The block size must be 64, as in adc~ and dac~. For other connections between
 * channels use [gr.patchbay~].
 *
 * - Bar: the power button (surface2 background with a ledon/ledoff icon that switches Pd's DSP on or off), the channels
 *   in use, S (solo: the other gr.adc~ objects, or the other gr.dac~ objects, fall silent), M (mute) and the microphone
 *   or speaker (a click mutes; crossed out while silent), and the arrow that shows or hides the meters and faders.
 * - Meters (shown by default): one thin level meter per channel in use ("all 1": every channel of the sound card),
 *   after its gain and before the mute; green, then yellow and orange near full scale, red when it clips. A click on
 *   the number of a channel switches it off or on.
 * - Faders: gr.dac~ starts with a single general gain slider, in dB from -60 (silence) to +12, with more
 *   travel near 0 dB and a scale ("faders general"). "faders horizontal" or "faders vertical" adds one gain per
 *   channel; "faders off" hides the sliders. gr.adc~ starts with no faders. Drag to set; double click for 0 dB.
 * - Messages: mute 0|1, solo 0|1, set <channels...> (new hardware channel for each outlet or inlet, as in adc~ and dac~),
 *   channel <channel> [0|1], reset (every channel on, 0 dB), gain dB (general), gain <channel> dB,
 *   expand [0|1], collapse, meter 0|1, faders off|general|horizontal|vertical, scale 0|1, all 0|1, length n (vertical
 *   faders), ramp ms, theme, dark 0|1.
 */

#include "gramsci.hpp"
#include "gr_audio_hw.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <set>
#include <vector>

#ifdef GR_DAC
#define GrAudioIo GrDacTilde
#else
#define GrAudioIo GrAdcTilde
#endif

class GrAudioIo : public gramsci::Object<GrAudioIo> {
public:
#ifdef GR_DAC
    static constexpr bool kDac = true;
    static constexpr const char* kName = "gr.dac~";
#else
    static constexpr bool kDac = false;
    static constexpr const char* kName = "gr.adc~";
#endif
    static constexpr int kMaxPorts = 128;          // rows of the patchbay
    static constexpr int kMaxHw = 128;             // hardware channels
    static constexpr float kHeaderH = 17.0f;
    static constexpr float kBarH = 28.0f;
    static constexpr float kCompactW = 140.0f;
    static constexpr float kMinWidth = 86.0f;
    static constexpr float kSwitchRow = 13.0f;     // a row without meter or fader, or with every channel
    static constexpr float kMeterRow = 9.0f;       // a meter
    static constexpr float kFaderRow = 14.0f;      // a meter with its fader
    static constexpr float kFaderW = 190.0f;       // smallest width with horizontal faders
    static constexpr float kTrackX = 22.0f;        // where the horizontal meters start
    static constexpr float kScaleRow = 11.0f;      // numbers above the horizontal faders
    static constexpr float kStripW = 24.0f;        // a vertical fader
    static constexpr float kAxisW = 22.0f;         // numbers at the left of the vertical faders
    static constexpr float kStripTop = 21.0f;      // from the bar to the top of a vertical fader
    static constexpr float kStripBottom = 18.0f;   // the value below it
    static constexpr int kMaxMeters = 32;          // rows shown
    static constexpr float kMinDb = -60.0f;        // bottom of meters and faders: silence
    static constexpr float kMaxDb = 12.0f;
    static constexpr float kFallDbs = 30.0f;       // meter fall, dB per second
    static constexpr float kAbsentAlpha = 0.4f;    // meters of channels the sound card does not have
    static constexpr int kClipTicks = 30;          // time the clip mark stays (50 ms each)
    enum Faders { NoFaders = 0, Horizontal = 1, Vertical = 2 };

    // routing (changed on Pd's thread, which also runs the DSP)
    std::vector<int> channels;                     // hardware channel of each outlet or inlet (arguments)
    using Row = std::pair<int, int>;               // outlet or inlet, channel of its signal (both from 0)
    std::vector<Row> rows;
    std::set<int> off;                             // hardware channels switched off
    float gain_db = 0.0f;                          // general
    std::map<int, float> channel_db;               // per hardware channel (only those not at 0 dB)
    bool mute = false;
    bool solo = false;             // the other objects of this class fall silent (gr.adc~ and gr.dac~ apart)
    bool dsp_on = true;            // Pd's DSP state, followed on the GUI tick (a click on the icon switches it)
    float ramp_ms = 10.0f;
    bool mc = false;                               // gr.adc~: one multichannel outlet (creation only)

    // look
    bool expanded = true;          // meters and faders shown
    bool meters = true;
    int fader_mode = kDac ? Horizontal : NoFaders;   // gr.dac~: a general gain slider; gr.adc~: meters only
    bool channel_faders = false;   // per-channel gains: only after "faders horizontal|vertical"
    bool scale = true;
    bool all_channels = false;     // a row for every channel of the sound card
    float length = 120.0f;         // travel of the vertical faders
    float compact_w = kCompactW;
    int expected_w = 0, expected_h = 0;            // last size set or seen (a user resize differs from it)
    bool dark = true;
    gramsci::Color c_bg, c_border, c_text, c_grid, c_header, c_sel, c_mute;
    gramsci::Color c_led{250, 192, 55, 255}, c_power_bg{20, 22, 28, 255};
    gramsci::Color c_led_on{60, 195, 120, 255}, c_led_off{69, 98, 82, 255};
    gramsci::Color c_vu{60, 200, 105, 255};

    // DSP
    float sr = 48000.0f;
    int block = 64;
    gramsci::HardwareAudio hw;
    std::vector<t_sample*> vec;                    // signal of each row
    std::vector<float> cur, tgt;                   // gain between row r and hardware channel h: [r * nhw + h]
    std::vector<int> active;                       // the entries of cur and tgt that are not both zero
    int nrows = 0, nhw = 0;                        // sizes of the current graph
    int ramp_left = 0;
    bool route_dirty = true;

    // meters: peaks since the last GUI tick (Pd's thread, like the DSP) and the levels shown
    std::vector<std::pair<int, float>> watched;    // gr.dac~: connections [r * nhw + h] and gain, before the mute
    std::vector<t_sample> sums;                    // gr.dac~: what this object sends to each channel
    struct Absent { int row, channel; float gain; };
    std::vector<Absent> absent;                    // gr.dac~: connections to channels the sound card does not have
    std::vector<t_sample> absent_sum;              // one block, to add up the rows of such a channel
    std::array<float, kMaxHw> peak{}, level{};     // linear since the tick; dB shown
    double meter_time = 0.0;

    // GUI
    int shown_hw = -1;                             // hardware channels seen by the last drawing
    std::array<int, kMaxHw> clip{};   // ticks left of each clip mark
    int fader = -1;                // fader being dragged: 0 the general one, h the channel h
    bool moved = false, dragging_db = false;
    float press_x = 0.0f, press_y = 0.0f, db_start = 0.0f;
    int click_h = -1;              // the last click on a fader, to tell a double click
    float click_x = 0.0f, click_y = 0.0f;
    std::chrono::steady_clock::time_point click_time;
    float shown_h = 0.0f;          // height and number of channels of the present size
    size_t shown_n = 0;
    t_clock* gui_clock = nullptr;

    ~GrAudioIo() {
        stopRenderWorker();     // before the members it draws from are destroyed
        if (gui_clock) clock_free(gui_clock);
        auto& all = instances();
        all.erase(std::remove(all.begin(), all.end(), this), all.end());
        if (solo) soloChanged();
    }

    // every object of this class (gr.adc~ and gr.dac~ are separate classes, so solo stays within one kind)
    static std::vector<GrAudioIo*>& instances() {
        static std::vector<GrAudioIo*> all;
        return all;
    }
    static bool anySolo() {
        for (const GrAudioIo* o : instances())
            if (o->solo) return true;
        return false;
    }
    // silent: muted here, or another object of the class has solo
    bool silenced() const { return mute || (!solo && anySolo()); }
    bool soloedOut() const { return !mute && !solo && anySolo(); }

    static void soloChanged() {
        for (GrAudioIo* o : instances()) o->changed();
    }

    void setTheme(bool isDark) {
        using gramsci::Color;
        dark = isDark;
        if (dark) {                                     // the colors of gr.buf~
            c_bg = Color(30, 34, 44, 255);      c_border = Color(55, 62, 78, 255);
            c_text = Color(150, 160, 180, 255); c_grid = Color(48, 55, 70, 180);
            c_header = Color(24, 27, 35, 255);  c_sel = Color(245, 195, 60, 255);
            c_mute = Color(230, 60, 70, 255);
            c_power_bg = Color(18, 20, 26, 255);
            c_led_on = Color(60, 195, 120, 255);
            c_led_off = Color(69, 98, 82, 255);
            c_vu = Color(60, 200, 105, 255);
        } else {
            c_bg = Color(240, 242, 246, 255);   c_border = Color(195, 200, 210, 255);
            c_text = Color(80, 90, 110, 255);   c_grid = Color(220, 225, 235, 180);
            c_header = Color(228, 231, 238, 255); c_sel = Color(230, 160, 30, 255);
            c_mute = Color(210, 50, 60, 255);
            c_power_bg = Color(224, 228, 234, 255);
            c_led_on = Color(40, 165, 90, 255);
            c_led_off = Color(132, 194, 157, 255);
            c_vu = Color(60, 200, 105, 255);
        }
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;  c_header = t.surface;  c_border = t.border;
        c_grid = t.grid;
        c_text = t.text;  c_sel = t.led;  c_mute = t.rec;  c_vu = t.vu;
        c_led = t.led;  c_power_bg = t.surface2;  c_led_on = t.ledOn;  c_led_off = t.ledOff;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        if (p.hasFlag("channels chan ch")) {
            channels = parseChannels(p.getText("channels chan ch"));
        } else {
            for (int i = 0; i < kMaxPorts; ++i) {
                const float v = p.getPositionalFloat(i, -1.0f);
                if (v < 0.0f) break;
                channels.push_back(clampi(v, 0, kMaxHw));
            }
        }
        if (channels.empty()) channels = {1, 2};
        mute = p.getBool("mute", false);
        instances().push_back(this);
        gain_db = clampDb(p.getFloat("gain", 0.0f));
        meters = p.getBool("meter meters", true);
        const auto faders = p.getValues("faders");
        int fader_choice = kDac ? 1 : 0;                // gr.dac~: general slider; gr.adc~: no faders
        if (!faders.empty()) {
            if (faders[0].is_symbol) {
                const std::string& name = faders[0].s;
                fader_choice = name == "off" ? 0 : name == "general" ? 1
                             : name == "horizontal" ? 2 : name == "vertical" ? 3 : 1;
            } else {
                fader_choice = clampi(faders[0].f, 0, 3);
            }
        }
        channel_faders = fader_choice >= 2;
        fader_mode = fader_choice == 0 ? NoFaders : fader_choice == 3 ? Vertical : Horizontal;
        scale = p.getBool("scale", true);
        all_channels = p.getBool("all", false);
        length = std::clamp(p.getFloat("length", 120.0f), 40.0f, 600.0f);
        level.fill(-200.0f);
        ramp_ms = std::clamp(p.getFloat("ramp", 10.0f), 0.0f, 10000.0f);
        mc = !kDac && p.getBool("mc", false);
        expanded = p.getBool("expanded expand", true);
        compact_w = std::clamp(p.getFloat("width w", kCompactW), kMinWidth, 2000.0f);
        sr = std::max(1.0f, sys_getsr());
        listRows(std::vector<int>(channels.size(), 1));

        setTheme(p.getBool("dark", true) && !p.getBool("light", false));
        useTheme(p);

        if (kDac) createSignalInlets(static_cast<int>(channels.size()));
        else {
            createDspOutlets(mc ? 1 : static_cast<int>(channels.size()), 0);
            hdr.inlets = 1;
        }
        meter_time = clock_getlogicaltime();
        if (this->hasGui()) {
            setResizable(true, static_cast<int>(kMinWidth), static_cast<int>(kBarH), false);
            shown_hw = hardwareCount();
            applySize();
            gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrAudioIo::onGuiTick));
            clock_delay(gui_clock, 50.0);
        }
    }

    // one row per channel of each signal; widths: channels of each inlet or outlet
    void listRows(const std::vector<int>& widths) {
        rows.clear();
        for (size_t i = 0; i < widths.size(); ++i)
            for (int s = 0; s < widths[i] && rows.size() < static_cast<size_t>(kMaxPorts); ++s)
                rows.push_back({static_cast<int>(i), s});
    }

    // hardware channel (from 1) of a row
    template <class F>
    void forRoutes(const Row& row, F&& fn) const {
        if (row.first >= static_cast<int>(channels.size())) return;
        const int first = channels[static_cast<size_t>(row.first)];
        if (first >= 1 && first + row.second <= kMaxHw) fn(first + row.second);   // as in dac~
    }

    // -------------------------------------------------------------------- DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0f;
        block = sp[0]->s_n;
        const int ports = static_cast<int>(channels.size());
        if (kDac) {
            std::vector<int> widths;
            for (int i = 0; i < ports; ++i) widths.push_back(std::max(1, static_cast<int>(sp[i]->s_nchans)));
            listRows(widths);
        } else {
            listRows(std::vector<int>(channels.size(), 1));
        }
        nrows = static_cast<int>(rows.size());
        vec.assign(static_cast<size_t>(nrows), nullptr);
        if (kDac) {
            for (int r = 0; r < nrows; ++r)
                vec[static_cast<size_t>(r)] = sp[rows[static_cast<size_t>(r)].first]->s_vec +
                                              rows[static_cast<size_t>(r)].second * block;
        } else if (mc) {                                 // sp[0] is the message inlet
            signal_setmultiout(&sp[1], nrows);
            for (int r = 0; r < nrows; ++r) vec[static_cast<size_t>(r)] = sp[1]->s_vec + r * block;
        } else {
            for (int r = 0; r < nrows; ++r) {
                signal_setmultiout(&sp[1 + r], 1);
                vec[static_cast<size_t>(r)] = sp[1 + r]->s_vec;
            }
        }

        hw = {};
        const bool sized = block == gramsci::kHardwareBlock;
        if (!sized)
            pd_error(&hdr.pd, "[%s] block size (%d) must be %d", kName, block, gramsci::kHardwareBlock);
        else if (!gramsci::hardwareAudio(hw))
            pd_error(&hdr.pd, "[%s] cannot reach the audio buffers of this version of Pure Data", kName);
        nhw = std::min(kDac ? hw.outChannels : hw.inChannels, kMaxHw);

        cur.assign(static_cast<size_t>(nrows) * static_cast<size_t>(nhw), 0.0f);
        tgt = cur;
        watched.clear();
        watched.reserve(cur.size());
        sums.assign(kDac ? static_cast<size_t>(nhw) * static_cast<size_t>(gramsci::kHardwareBlock) : 0u, 0.0f);
        active.clear();
        active.reserve(cur.size());      // filled on the audio thread without allocating
        absent.clear();
        absent.reserve(static_cast<size_t>(nrows) * 2);
        absent_sum.assign(kDac ? static_cast<size_t>(block) : 0u, 0.0f);
        computeTargets();
        cur = tgt;                       // a new graph starts at the target, without a fade
        listActive();
        ramp_left = 0;
        route_dirty = false;
        repaint(gramsci::LAYER_ALL);
        dsp_add(&GrAudioIo::performCallback, 1, this);
    }

    // gain of a hardware channel: the general fader times its own
    float linearGain(int h) const {
        const auto it = channel_db.find(h);
        const float own = it == channel_db.end() ? 0.0f : it->second;
        if (gain_db <= kMinDb || own <= kMinDb) return 0.0f;
        return std::pow(10.0f, (gain_db + own) / 20.0f);
    }

    void computeTargets() {
        std::fill(tgt.begin(), tgt.end(), 0.0f);
        watched.clear();
        absent.clear();
        if (kDac)                                   // metered only: there is nowhere to send them
            for (int r = 0; r < nrows; ++r)
                forRoutes(rows[static_cast<size_t>(r)], [&](int h) {
                    if (h > nhw && !off.count(h)) absent.push_back({r, h, linearGain(h)});
                });
        if (nhw <= 0) return;
        for (int r = 0; r < nrows; ++r)
            forRoutes(rows[static_cast<size_t>(r)], [&](int h) {
                if (h > nhw || off.count(h)) return;
                const size_t k = static_cast<size_t>(r * nhw + h - 1);
                const float g = linearGain(h);
                if (kDac) watched.push_back({static_cast<int>(k), g});
                if (!silenced()) tgt[k] = g;
            });
    }

    // the routes that sound now or are going to: only they are walked by each block
    void listActive() {
        active.clear();
        for (size_t k = 0; k < cur.size(); ++k)
            if (cur[k] != 0.0f || tgt[k] != 0.0f) active.push_back(static_cast<int>(k));
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrAudioIo*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const int n = block;
        if (route_dirty) {
            route_dirty = false;
            computeTargets();
            ramp_left = static_cast<int>(ramp_ms * 0.001f * sr);
            if (ramp_left <= 0) cur = tgt;
            listActive();
        }
        if (meters && expanded) measure(n);
        if (!kDac)
            for (t_sample* v : vec) std::fill(v, v + n, 0.0f);

        // part of the fade done by the end of this block
        const bool fading = ramp_left > 0;
        const int fade_n = fading ? std::min(n, ramp_left) : 0;
        const float done = fading ? static_cast<float>(fade_n) / static_cast<float>(ramp_left) : 1.0f;
        for (const int route : active) {                 // never filled when the block size is not 64
            const size_t k = static_cast<size_t>(route);
            const int r = route / nhw, h = route % nhw;
            const t_sample* src = kDac ? vec[static_cast<size_t>(r)] : hw.in + h * gramsci::kHardwareBlock;
            t_sample* dst = kDac ? hw.out + h * gramsci::kHardwareBlock : vec[static_cast<size_t>(r)];
            const float a = cur[k], b = tgt[k];
            if (!fading || a == b) {
                for (int s = 0; s < n; ++s) dst[s] += a * src[s];
                continue;
            }
            const float end = a + (b - a) * done;
            const float inc = (end - a) / static_cast<float>(fade_n);
            float g = a;
            for (int s = 0; s < fade_n; ++s) { g += inc; dst[s] += g * src[s]; }
            for (int s = fade_n; s < n; ++s) dst[s] += end * src[s];
            cur[k] = end;
        }
        if (fading) {
            ramp_left -= fade_n;
            if (ramp_left <= 0) {
                cur = tgt;
                listActive();
            }
        }
    }

    // level of each hardware channel after its faders and before the mute: gr.adc~ reads the inputs; gr.dac~
    // adds up what it sends to each output
    // gr.dac~: the channels the sound card lacks, from the signals themselves
    void measureAbsent(int n) {
        if (static_cast<int>(absent_sum.size()) < n) return;
        for (size_t i = 0; i < absent.size(); ++i) {
            const int h = absent[i].channel;
            bool done = false;
            for (size_t j = 0; j < i && !done; ++j) done = absent[j].channel == h;
            if (done) continue;
            std::fill(absent_sum.begin(), absent_sum.begin() + n, 0.0f);
            for (size_t j = i; j < absent.size(); ++j) {
                if (absent[j].channel != h) continue;
                const t_sample* src = vec[static_cast<size_t>(absent[j].row)];
                for (int s = 0; s < n; ++s) absent_sum[static_cast<size_t>(s)] += absent[j].gain * src[s];
            }
            float pk = 0.0f;
            for (int s = 0; s < n; ++s) pk = std::max(pk, static_cast<float>(std::fabs(absent_sum[static_cast<size_t>(s)])));
            peak[static_cast<size_t>(h - 1)] = std::max(peak[static_cast<size_t>(h - 1)], pk);
        }
    }

    void measure(int n) {
        if (kDac) measureAbsent(n);
        if (nhw <= 0 || n != gramsci::kHardwareBlock) return;
        if (kDac) {
            if (watched.empty()) return;
            std::fill(sums.begin(), sums.end(), 0.0f);
            for (const auto& [k, g] : watched) {
                const t_sample* src = vec[static_cast<size_t>(k / nhw)];
                t_sample* sum = sums.data() + static_cast<size_t>(k % nhw) * static_cast<size_t>(n);
                for (int s = 0; s < n; ++s) sum[s] += g * src[s];
            }
        }
        for (int h = 0; h < nhw; ++h) {
            const t_sample* v = kDac ? sums.data() + static_cast<size_t>(h) * static_cast<size_t>(n)
                                     : hw.in + h * gramsci::kHardwareBlock;
            float pk = 0.0f;
            for (int s = 0; s < n; ++s) pk = std::max(pk, static_cast<float>(std::fabs(v[s])));
            if (!kDac) pk *= off.count(h + 1) ? 0.0f : linearGain(h + 1);
            peak[static_cast<size_t>(h)] = std::max(peak[static_cast<size_t>(h)], pk);
        }
    }

    // ---------------------------------------------------------------- drawing
    int hardwareCount() const { return std::min(kDac ? sys_get_outchannels() : sys_get_inchannels(), kMaxHw); }

    // columns: the hardware channels, and any channel in use beyond them
    int columns() const {
        int n = std::max(shown_hw, 1);
        for (const Row& row : rows) forRoutes(row, [&](int h) { n = std::max(n, h); });
        return n;
    }

    // hardware channels with a connection (switched off ones too, if asked)
    std::set<int> usedChannels(bool withOff) const {
        std::set<int> used;
        for (const Row& row : rows) forRoutes(row, [&](int h) { if (withOff || !off.count(h)) used.insert(h); });
        return used;
    }

    // the channels with a meter or a fader: those in use, or every one of the sound card
    std::vector<int> shownChannels() const {
        std::vector<int> list;
        if (!expanded) return list;
        if (all_channels) for (int h = 1; h <= std::min(columns(), kMaxMeters); ++h) list.push_back(h);
        else for (const int h : usedChannels(true)) { if (list.size() < kMaxMeters) list.push_back(h); }
        return list;
    }

    bool hasFaders() const { return fader_mode != NoFaders; }
    bool vertical() const { return fader_mode == Vertical; }
    // 0 off, 1 general only, 2 horizontal with every channel, 3 vertical with every channel
    int faderChoice() const {
        if (!hasFaders()) return 0;
        if (!channel_faders) return 1;
        return vertical() ? 3 : 2;
    }
    bool showsFader(int h) const { return hasFaders() && (channel_faders || h == 0); }

    // rows (or strips): with faders the general one comes first
    int slots(const std::vector<int>& list) const { return static_cast<int>(list.size()) + (hasFaders() ? 1 : 0); }
    int channelOfSlot(const std::vector<int>& list, int i) const {       // 0: the general fader
        if (hasFaders()) return i == 0 ? 0 : list[static_cast<size_t>(i - 1)];
        return list[static_cast<size_t>(i)];
    }
    int slotOf(const std::vector<int>& list, int h) const {
        for (int i = 0; i < slots(list); ++i)
            if (channelOfSlot(list, i) == h) return i;
        return 0;
    }

    float rowHeight() const {
        return hasFaders() ? kFaderRow : all_channels || !meters ? kSwitchRow : kMeterRow;
    }
    float scaleHeight() const { return hasFaders() && scale ? kScaleRow : 0.0f; }
    float rowsTop() const { return kHeaderH + kBarH + 2.0f + scaleHeight(); }

    // height below the bar
    float sectionHeight() const {
        if (!expanded) return 0.0f;
        if (vertical()) return kStripTop + length + kStripBottom;
        const int n = slots(shownChannels());
        return n == 0 ? 0.0f : static_cast<float>(n) * rowHeight() + scaleHeight() + 4.0f;
    }

    float axisWidth() const { return scale ? kAxisW : 5.0f; }
    float verticalWidth() const {
        return std::max(kCompactW, axisWidth() + kStripW * static_cast<float>(slots(shownChannels())) + 5.0f);
    }
    float trackTop() const { return kHeaderH + kBarH + kStripTop; }
    float trackEnd() const { return static_cast<float>(width()) - (hasFaders() ? 38.0f : 7.0f); }
    float trackWidth() const { return std::max(4.0f, trackEnd() - kTrackX); }

    // The fader law, shared with the meters: more travel near 0 dB
    struct Law { float db, at; };
    static const std::array<Law, 9>& law() {
        static const std::array<Law, 9> table{{{-60.0f, 0.0f}, {-48.0f, 0.08f}, {-36.0f, 0.18f}, {-24.0f, 0.32f},
                                               {-12.0f, 0.52f}, {-6.0f, 0.65f}, {0.0f, 0.78f}, {6.0f, 0.89f},
                                               {12.0f, 1.0f}}};
        return table;
    }
    static float position(float db) {
        const auto& t = law();
        if (!(db > t.front().db)) return 0.0f;
        for (size_t i = 1; i < t.size(); ++i)
            if (db <= t[i].db) return t[i - 1].at + (t[i].at - t[i - 1].at) * (db - t[i - 1].db) / (t[i].db - t[i - 1].db);
        return 1.0f;
    }
    static float dbAt(float at) {
        const auto& t = law();
        if (!(at > 0.0f)) return kMinDb;
        for (size_t i = 1; i < t.size(); ++i)
            if (at <= t[i].at) return t[i - 1].db + (t[i].db - t[i - 1].db) * (at - t[i - 1].at) / (t[i].at - t[i - 1].at);
        return kMaxDb;
    }

    // where the fader of channel h (0: the general one) is drawn for a gain
    void faderPoint(int h, float db, float& x, float& y) const {
        const std::vector<int> list = shownChannels();
        const float i = static_cast<float>(slotOf(list, h));
        if (vertical()) {
            x = axisWidth() + (i + 0.5f) * kStripW + 2.0f;
            y = trackTop() + length * (1.0f - position(db));
        } else {
            x = kTrackX + trackWidth() * position(db);
            y = rowsTop() + (i + 0.5f) * rowHeight();
        }
    }

    float gainOf(int h) const {
        if (h == 0) return gain_db;
        const auto it = channel_db.find(h);
        return it == channel_db.end() ? 0.0f : it->second;
    }

    static std::string dbText(float db) {
        if (db <= kMinDb) return "-inf";
        char b[16];
        std::snprintf(b, sizeof b, "%.1f", db);
        return b;
    }

    // gr.dac~: a channel the sound card does not have; its meter is drawn faded
    bool isAbsent(int h) const { return kDac && h > std::max(shown_hw, 0); }

    // the part of a meter between two positions (0..1) of its colour band, handed to `rect`
    template <class Rect>
    void meterBands(gramsci::Graphics& g, float db, bool dimmed, Rect&& rect, float alpha = 1.0f) const {
        const float top = position(db);
        if (!(top > 0.0f)) return;
        if (dimmed) {
            g.setColor(c_text.withAlpha(0.45f));
            rect(0.0f, top);
            return;
        }
        struct Band { float upTo; gramsci::Color color; };
        const Band bands[] = {{-18.0f, c_vu}, {-9.0f, gramsci::Color(225, 215, 60, 255)},
                              {-0.05f, gramsci::Color(245, 145, 40, 255)}, {kMaxDb, gramsci::Color(235, 50, 55, 255)}};
        float from = 0.0f;
        for (const Band& b : bands) {
            const float to = std::min(top, position(b.upTo));
            if (to > from) {
                g.setColor(alpha < 1.0f ? b.color.withAlpha(alpha) : b.color);
                rect(from, to);
            }
            from = position(b.upTo);
            if (from >= top) break;
        }
    }

    // dB marks of the scale, the most useful first: those that do not fit are left out
    static const std::array<float, 8>& marks() {
        static const std::array<float, 8> list{{0.0f, -12.0f, 12.0f, -24.0f, -48.0f, -6.0f, 6.0f, -36.0f}};
        return list;
    }
    static std::string markText(float db) {
        return (db > 0.0f ? "+" : "") + std::to_string(static_cast<int>(db));
    }

    void drawChip(gramsci::Graphics& g, int h, bool used, float x, float y, float w, float h_) {
        const bool silent = h > 0 && off.count(h) != 0;
        if (silent || (h > 0 && used && (all_channels || vertical()))) {
            g.setColor(silent ? c_mute.withAlpha(0.3f) : c_sel.withAlpha(0.22f));
            g.fillRoundedRect(x, y, w, h_, 2.0f);
        }
        g.setColor(silent ? c_mute : c_text.withAlpha((h == 0 || used) && !(h > 0 && isAbsent(h)) ? 0.95f : 0.45f));
    }

    void drawHorizontal(gramsci::Graphics& g) {
        const std::vector<int> list = shownChannels();
        const std::set<int> used = usedChannels(false);
        const float rh = rowHeight(), x0 = kTrackX, w = trackWidth(), top = rowsTop();
        const float fs = hasFaders() || all_channels ? 8.0f : 7.0f;
        if (scaleHeight() > 0.0f) {
            std::vector<std::pair<float, float>> taken;
            for (const float db : marks()) {
                const std::string t = markText(db);
                const float x = x0 + w * position(db), tw = textWidth(t, 6.5f);
                const float left = std::clamp(x - tw * 0.5f, x0 - 4.0f, x0 + w + 6.0f - tw), right = left + tw;
                bool fits = true;
                for (const auto& [a, b] : taken) fits = fits && (right + 3.0f <= a || left >= b + 3.0f);
                if (!fits) continue;
                taken.push_back({left, right});
                g.setColor(c_text.withAlpha(db == 0.0f ? 1.0f : 0.7f));
                drawTextCY(g, t, left, kHeaderH + kBarH + 7.0f, tw + 4.0f, 6.5f);
                g.setColor(c_text.withAlpha(db == 0.0f ? 0.35f : 0.14f));
                g.fillRect(x, top, 1.0f, static_cast<float>(slots(list)) * rh);
            }
        }
        for (int i = 0; i < slots(list); ++i) {
            const int h = channelOfSlot(list, i);
            const float cy = top + (static_cast<float>(i) + 0.5f) * rh;
            const bool lit = h == 0 || used.count(h) != 0;
            const std::string name = h == 0 ? "all" : std::to_string(h);
            const float tw = textWidth(name, fs);
            drawChip(g, h, lit, 3.0f, cy - rh * 0.5f + 0.5f, x0 - 6.0f, rh - 1.0f);
            drawTextCY(g, name, x0 - 5.0f - tw, cy, tw + 4.0f, fs);
            const float t = hasFaders() ? 4.0f : std::max(3.0f, rh * 0.4f);
            g.setColor(c_grid);
            g.fillRect(x0, cy - t * 0.5f, w, t);
            if (h > 0 && meters) {
                meterBands(g, level[static_cast<size_t>(h - 1)], silenced() || !lit,
                           [&](float a, float b) { g.fillRect(x0 + w * a, cy - t * 0.5f, w * (b - a), t); },
                           isAbsent(h) ? kAbsentAlpha : 1.0f);
                if (clip[static_cast<size_t>(h - 1)] > 0) {
                    g.setColor(gramsci::Color(235, 50, 55, 255));
                    g.fillRect(x0 + w - 4.0f, cy - t * 0.5f - 1.0f, 4.0f, t + 2.0f);
                }
            }
            if (showsFader(h)) {
                const float db = gainOf(h);
                g.setColor(c_text);
                g.fillRoundedRect(x0 + w * position(db) - 2.0f, cy - 5.5f, 4.0f, 11.0f, 1.5f);
                const std::string v = dbText(db);
                const float vw = textWidth(v, 7.5f);
                g.setColor(c_text.withAlpha(db == 0.0f ? 0.6f : 1.0f));
                drawTextCY(g, v, static_cast<float>(width()) - 5.0f - vw, cy, vw + 4.0f, 7.5f);
            }
        }
    }

    void drawVertical(gramsci::Graphics& g) {
        const std::vector<int> list = shownChannels();
        const std::set<int> used = usedChannels(false);
        const float top = trackTop(), len = length, x0 = axisWidth();
        const float right = x0 + kStripW * static_cast<float>(slots(list));
        if (scale) {
            std::vector<float> taken;
            for (const float db : marks()) {
                const float y = top + len * (1.0f - position(db));
                bool fits = true;
                for (const float other : taken) fits = fits && std::fabs(other - y) >= 8.0f;
                if (!fits) continue;
                taken.push_back(y);
                const std::string t = markText(db);
                const float tw = textWidth(t, 6.5f);
                g.setColor(c_text.withAlpha(db == 0.0f ? 1.0f : 0.7f));
                drawTextCY(g, t, x0 - 2.0f - tw, y, tw + 4.0f, 6.5f);
                g.setColor(c_text.withAlpha(db == 0.0f ? 0.35f : 0.14f));
                g.fillRect(x0, y, right - x0, 1.0f);
            }
        }
        for (int i = 0; i < slots(list); ++i) {
            const int h = channelOfSlot(list, i);
            const float left = x0 + kStripW * static_cast<float>(i), cx = left + kStripW * 0.5f;
            const bool lit = h == 0 || used.count(h) != 0;
            const std::string name = h == 0 ? "all" : std::to_string(h);
            const float tw = textWidth(name, 8.0f);
            drawChip(g, h, lit, left + 2.0f, kHeaderH + kBarH + 3.0f, kStripW - 4.0f, 12.0f);
            drawTextCY(g, name, cx - tw * 0.5f, kHeaderH + kBarH + 9.0f, tw + 4.0f, 8.0f);
            if (h > 0 && meters) {
                g.setColor(c_grid);
                g.fillRect(cx - 7.0f, top, 4.0f, len);
                meterBands(g, level[static_cast<size_t>(h - 1)], silenced() || !lit,
                           [&](float a, float b) { g.fillRect(cx - 7.0f, top + len * (1.0f - b), 4.0f, len * (b - a)); },
                           isAbsent(h) ? kAbsentAlpha : 1.0f);
                if (clip[static_cast<size_t>(h - 1)] > 0) {
                    g.setColor(gramsci::Color(235, 50, 55, 255));
                    g.fillRect(cx - 8.0f, top - 4.0f, 6.0f, 4.0f);
                }
            }
            if (showsFader(h)) {
                const float db = gainOf(h), y = top + len * (1.0f - position(db));
                g.setColor(c_grid);
                g.fillRect(cx + 1.0f, top, 2.0f, len);
                g.setColor(c_text);
                g.fillRoundedRect(cx - 4.0f, y - 3.0f, 12.0f, 6.0f, 1.5f);
                const std::string v = dbText(db);
                const float vw = textWidth(v, 7.0f);
                g.setColor(c_text.withAlpha(db == 0.0f ? 0.6f : 1.0f));
                drawTextCY(g, v, cx - vw * 0.5f, top + len + 10.0f, vw + 4.0f, 7.0f);
            }
        }
    }

    // the hardware channels in use, for the bar: "1 2", or "1-8" for a run
    std::string summary() const {
        const std::set<int> used = usedChannels(false);
        std::string out;
        for (auto it = used.begin(); it != used.end();) {
            auto end = it;
            int last = *it;
            while (std::next(end) != used.end() && *std::next(end) == last + 1) { ++end; ++last; }
            if (!out.empty()) out += ' ';
            out += std::to_string(*it);
            if (last > *it) out += (last == *it + 1 ? " " : "-") + std::to_string(last);
            it = std::next(end);
        }
        return out.empty() ? "-" : out;
    }

    // the bar, from the right: arrow, icon, M, S; the power button at the left
    float iconLeft() const { return static_cast<float>(width()) - (expanded ? 24.0f : 40.0f); }
    float muteLeft() const { return iconLeft() - 18.0f; }
    float soloLeft() const { return muteLeft() - 17.0f; }
    bool showSolo() const { return width() >= 120; }
    std::string barDbText() const { return gain_db <= kMinDb ? "-inf" : (dbText(gain_db) + "dB"); }
    float barDbWidth() const { return std::max(34.0f, textWidth(barDbText(), 8.5f) + 6.0f); }
    float barDbLeft() const { return (showSolo() ? soloLeft() : muteLeft()) - barDbWidth() - 5.0f; }
    static constexpr float kPowerW = 22.0f, kLedW = 15.0f;

    // a letter in a small box lit as a LED (tint, outline and letter in the color); dim when off
    void drawLed(gramsci::Graphics& g, const char* letter, float x, float cy, bool on, bool half, const gramsci::Color& col) {
        const float y = cy - kLedW * 0.5f;
        if (on) {
            g.setColor(col.withAlpha(0.18f));
            g.fillRoundedRect(x, y, kLedW, kLedW, 3.0f);
        }
        g.setColor(on ? col.withAlpha(0.85f) : half ? col.withAlpha(0.45f) : c_grid);
        g.strokeRoundedRect(x + 0.5f, y + 0.5f, kLedW - 1.0f, kLedW - 1.0f, 3.0f, 1.0f);
        const float lw = textWidth(letter, 8.5f);
        g.setColor(on ? col : half ? col.withAlpha(0.6f) : c_text.withAlpha(0.55f));
        drawTextCY(g, letter, x + (kLedW - lw) * 0.5f, cy, lw + 4.0f, 8.5f);
    }

    void drawHeader(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), cy = kHeaderH * 0.5f;
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, kHeaderH - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, kHeaderH, W - 1.0f, kHeaderH, 1.0f);
        }
        this->drawObjectName(g, kDac ? "gr.dac~" : "gr.adc~", 8.0f, cy, 8.5f, c_text, c_header);
        g.setColor(c_text.withAlpha(0.75f));
        const float d = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy + d, W - 11.0f, cy - d, 1.4f);
        g.drawLine(W - 11.0f, cy - d, W - 8.0f, cy + d, 1.4f);
    }

    void drawBar(gramsci::Graphics& g) {
        const float W = static_cast<float>(width());
        const float top = expanded ? kHeaderH : 0.0f;
        const float cy = top + kBarH * 0.5f;

        // power: Pd's DSP, surface2 background with ledOn / ledOff icon
        const float px = 4.0f, pw = kPowerW, ph = 20.0f;
        g.setColor(c_power_bg);
        g.fillRoundedRect(px, cy - ph * 0.5f, pw, ph, 4.0f);
        g.setColor(dsp_on ? c_led_on.withAlpha(0.65f) : c_grid);
        g.strokeRoundedRect(px + 0.5f, cy - ph * 0.5f + 0.5f, pw - 1.0f, ph - 1.0f, 4.0f, 1.0f);
        g.setColor(dsp_on ? c_led_on : c_led_off);
        g.drawLucideIcon("power", px + (pw - 13.0f) * 0.5f, cy - 6.5f, 13.0f, 1.7f, false);

        const float dbx = barDbLeft(), dbw = barDbWidth();
        const bool show_db = dbx >= 32.0f;
        const float sum_limit = show_db ? dbx : (showSolo() ? soloLeft() : muteLeft());
        const std::string used = summary();
        const float tw = textWidth(used, 9.0f);
        if (31.0f + tw <= sum_limit - 4.0f) {
            g.setColor(c_text);
            drawTextCY(g, used, 31.0f, cy, tw + 4.0f, 9.0f);
        }
        if (show_db) {
            const std::string dbt = barDbText();
            g.setColor(dragging_db ? c_sel.withAlpha(0.18f) : c_grid.withAlpha(0.35f));
            g.fillRoundedRect(dbx, cy - 7.5f, dbw, 15.0f, 3.0f);
            g.setColor(dragging_db ? c_sel : c_led);
            drawTextCY(g, dbt, dbx + 3.0f, cy, dbw - 4.0f, 8.5f);
        }

        if (showSolo()) drawLed(g, "S", soloLeft(), cy, solo, false, c_led);
        drawLed(g, "M", muteLeft(), cy, mute, soloedOut(), c_mute);

        // the microphone or speaker: crossed out while silent
        const bool quiet = silenced();
        const char* icon = kDac ? (quiet ? "volume-x" : "volume-2") : (quiet ? "mic-off" : "mic");
        g.setColor(c_text.withAlpha(0.45f));
        if (mute) g.setColor(c_mute);
        else if (!quiet) g.setColor(c_text.withAlpha(0.9f));
        g.drawLucideIcon(icon, iconLeft() + 1.0f, cy - 8.0f, 16.0f, 1.6f, false);

        if (!expanded) {
            g.setColor(c_text.withAlpha(0.75f));
            g.drawLine(W - 14.0f, cy - 1.8f, W - 11.0f, cy + 1.8f, 1.4f);
            g.drawLine(W - 11.0f, cy + 1.8f, W - 8.0f, cy - 1.8f, 1.4f);
        }
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        if (expanded) {
            drawHeader(g);
            drawBar(g);
            if (vertical()) drawVertical(g);
            else drawHorizontal(g);
        } else {
            drawBar(g);
        }
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int) {
        fader = -1;
        dragging_db = false;
        const float W = static_cast<float>(width());
        if (expanded && y < kHeaderH) {
            if (x >= W - 20.0f) setExpanded(false);
            return;
        }
        const float bar_top = expanded ? kHeaderH : 0.0f;
        if (y < bar_top + kBarH) {
            if (!expanded && x >= W - 19.0f) { setExpanded(true); return; }
            if (x < 4.0f + kPowerW + 2.0f) toggleDsp();          // the power button: DSP on / off
            else if (x >= muteLeft() - 1.0f && x < iconLeft() + 19.0f) setMute(!mute);    // M or the icon
            else if (showSolo() && x >= soloLeft() - 1.0f && x < muteLeft() - 1.0f) setSolo(!solo);
            else {
                const float dbx = barDbLeft(), dbw = barDbWidth();
                if (dbx >= 32.0f && x >= dbx && x < dbx + dbw) {
                    const auto now = std::chrono::steady_clock::now();
                    if (click_h == -2 && now - click_time < std::chrono::milliseconds(450) &&
                        std::fabs(x - click_x) < 8.0f && std::fabs(y - click_y) < 8.0f) {
                        click_h = -1;
                        setGain(0, 0.0f);
                        return;
                    }
                    click_h = -2;
                    click_time = now;
                    click_x = press_x = x;
                    click_y = press_y = y;
                    db_start = gain_db;
                    dragging_db = true;
                    repaint(gramsci::LAYER_MAIN);
                }
            }
            return;
        }
        if (!expanded) return;
        const std::vector<int> list = shownChannels();
        const int i = static_cast<int>(std::floor(vertical() ? (x - axisWidth()) / kStripW
                                                             : (y - rowsTop()) / rowHeight()));
        if (i < 0 || i >= slots(list) || (vertical() ? x < axisWidth() : y < rowsTop())) return;
        const int h = channelOfSlot(list, i);
        if (vertical() ? y < trackTop() - 5.0f : x < kTrackX) {             // the number: off or on
            if (h > 0) setChannel(h, off.count(h) != 0);
            return;
        }
        if (!hasFaders() || (h > 0 && !channel_faders)) return;
        const auto now = std::chrono::steady_clock::now();
        if (h == click_h && now - click_time < std::chrono::milliseconds(450) &&
            std::fabs(x - click_x) < 8.0f && std::fabs(y - click_y) < 8.0f) {
            click_h = -1;
            setGain(h, 0.0f);                           // double click
            return;
        }
        click_h = h;
        click_time = now;
        click_x = press_x = x;
        click_y = press_y = y;
        fader = h;                                      // the gain changes only if the mouse moves
        moved = false;
    }

    // steps of half a dB, with a notch at 0
    void mouseDragged(float x, float y, float, float, int) {
        if (dragging_db) {
            const float delta = ((x - press_x) - (y - press_y)) * 0.25f;
            float db = std::round((db_start + delta) * 2.0f) * 0.5f;
            if (std::fabs(db) <= 0.3f) db = 0.0f;
            setGain(0, clampDb(db));
            return;
        }
        if (fader < 0) return;
        if (!moved && std::fabs(x - press_x) + std::fabs(y - press_y) < 2.0f) return;
        moved = true;
        click_h = -1;
        const float at = vertical() ? 1.0f - (y - trackTop()) / length : (x - kTrackX) / trackWidth();
        float db = std::round(dbAt(std::clamp(at, 0.0f, 1.0f)) * 2.0f) * 0.5f;
        if (std::fabs(db) <= 0.5f) db = 0.0f;
        setGain(fader, db);
    }

    void mouseReleased(float, float, int) {
        fader = -1;
        if (dragging_db) {
            dragging_db = false;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // ---------------------------------------------------------------- changes
    void changed() {
        route_dirty = true;
        repaint(gramsci::LAYER_ALL);
    }

    // DSP on or off for the whole Pd, as the "pd dsp" message does
    void toggleDsp() {
        t_pd* pd = gensym("pd")->s_thing;
        if (!pd) return;
        t_atom a;
        SETFLOAT(&a, pd_getdspstate() ? 0.0f : 1.0f);
        pd_typedmess(pd, gensym("dsp"), 1, &a);
    }

    void setMute(bool on) {
        if (on == mute) return;
        mute = on;
        changed();
    }

    void setSolo(bool on) {
        if (on == solo) return;
        solo = on;
        soloChanged();
    }

    // h = 0: the general gain
    void setGain(int h, float db) {
        db = clampDb(db);
        if (h == 0) {
            if (db == gain_db) return;
            gain_db = db;
        } else {
            if (h < 1 || h > kMaxHw) return;
            const auto it = channel_db.find(h);
            if (db == (it == channel_db.end() ? 0.0f : it->second)) return;
            if (db == 0.0f) channel_db.erase(h);
            else channel_db[h] = db;
        }
        changed();
    }

    void setChannel(int h, bool on) {
        if (h < 1 || h > kMaxHw || (off.count(h) == 0) == on) return;
        if (on) off.erase(h);
        else off.insert(h);
        changed();
    }

    // new hardware channel for each outlet or inlet; the patchbay starts again from them
    void setChannels(const std::vector<int>& list) {
        std::vector<int> next = channels;
        for (size_t i = 0; i < next.size() && i < list.size(); ++i) next[i] = std::clamp(list[i], 0, kMaxHw);
        if (next == channels) return;
        channels = next;
        changed();
        autoSize();
    }

    // size of the object for the present rows or strips
    void applySize() {
        shown_h = sectionHeight();
        shown_n = shownChannels().size();
        float w = compact_w;
        if (expanded && vertical()) w = verticalWidth();
        else if (expanded && hasFaders()) w = std::max(compact_w, kFaderW);
        setSize(w, expanded ? (kHeaderH + kBarH + shown_h) : kBarH);
        expected_w = width();
        expected_h = height();
    }

    void autoSize() { applySize(); }

    void setExpanded(bool on) {
        expanded = on;
        shown_hw = hardwareCount();
        level.fill(-200.0f);
        clip.fill(0);
        applySize();
        repaint(gramsci::LAYER_ALL);
    }

    // a resize by the user. With vertical faders the height sets their travel; otherwise the width is kept, and
    // dragging down shows the meters, dragging up hides them
    void onResized(int w, int h) {
        if (w == expected_w && h == expected_h) return;             // our own size, echoed back
        const bool strips = expanded && vertical();
        if (!restoringState()) {
            if (strips && h > static_cast<int>(kHeaderH + kBarH) + 30)
                length = std::clamp(length + static_cast<float>(h - expected_h), 40.0f, 600.0f);
            else if (h > expected_h + 4) expanded = true;
            else if (h < expected_h - 4) expanded = false;
        }
        if (!strips) compact_w = std::max(kMinWidth, static_cast<float>(w));
        applySize();
        repaint(gramsci::LAYER_ALL);
    }

    // --------------------------------------------------------------- messages
    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "set") {
            std::vector<int> list;
            for (int i = 0; i < argc; ++i) list.push_back(clampi(num(i, 0.0f), 0, kMaxHw));
            setChannels(list);
        }
        else if (sel == "channel") { if (argc >= 1) setChannel(clampi(num(0, 0.0f), 0, kMaxHw), num(1, 1.0f) != 0.0f); }
        else if (sel == "reset") {
            off.clear();
            channel_db.clear();
            changed();
            autoSize();
        }
        else if (sel == "expand") setExpanded(argc == 0 || num(0, 1.0f) != 0.0f);
        else if (sel == "collapse") setExpanded(false);
        else if (!setParam(sel, argc, argv))
            pd_error(&hdr.pd, "[%s] unknown message: %s", kName, sel.c_str());
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        if (sel == "mute") setMute(num(1.0f) != 0.0f);
        else if (sel == "solo") setSolo(num(1.0f) != 0.0f);
        else if (sel == "channels" || sel == "chan" || sel == "ch") { // properties: one word, such as 1,2,5
            std::string text;
            for (int i = 0; i < argc; ++i) {
                char b[MAXPDSTRING];
                atom_string(&argv[i], b, sizeof b);
                text += std::string(b) + " ";
            }
            setChannels(parseChannels(text));
        }
        else if (sel == "gain") {                        // gain <dB>, or gain <channel> <dB>
            if (argc >= 2) setGain(std::clamp(static_cast<int>(num(0.0f)), 1, kMaxHw), atom_getfloat(&argv[1]));
            else setGain(0, num(0.0f));
        }
        else if (sel == "meter" || sel == "meters") { meters = num(1.0f) != 0.0f; level.fill(-200.0f); clip.fill(0); applySize(); }
        else if (sel == "faders") {
            const int choice = argc == 0 ? 1
                             : gramsci::choiceIndex(argc, argv, {"off", "general", "horizontal", "vertical"},
                                                    faderChoice());
            channel_faders = choice >= 2;
            fader_mode = choice == 0 ? NoFaders : choice == 3 ? Vertical : Horizontal;
            applySize();
        }
        else if (sel == "scale") { scale = num(1.0f) != 0.0f; applySize(); }
        else if (sel == "all") { all_channels = num(1.0f) != 0.0f; applySize(); }
        else if (sel == "length") { length = std::clamp(num(120.0f), 40.0f, 600.0f); applySize(); }
        else if (sel == "ramp") ramp_ms = std::clamp(num(10.0f), 0.0f, 10000.0f);
        else if (sel == "expanded") setExpanded(num(1.0f) != 0.0f);
        else if (sel == "dark") { setTheme(num(1.0f) != 0.0f); clearThemeName(); }
        else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    std::string channelList() const {
        std::string t;
        for (const int c : channels) t += (t.empty() ? "" : ",") + std::to_string(c);
        return t;
    }

    std::string propertyArgName(const std::string& m) const {
        return m == "solo" ? "" : m;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Audio");
        b.addText(kDac ? "Output of each inlet" : "Input of each outlet", "channels", channelList().c_str());
        b.addBool("Mute", "mute", mute);
        b.addBool(kDac ? "Solo (the other gr.dac~ fall silent)" : "Solo (the other gr.adc~ fall silent)", "solo", solo);
        b.addFloat("Gain (dB)", "gain", gain_db, kMinDb, kMaxDb);
        b.addFloat("Fade (ms)", "ramp", ramp_ms, 0.0f, 10000.0f);

        b.section("View");
        b.addBool("Show meters and faders", "expanded", expanded);
        b.addBool("Meters", "meter", meters);
        b.addCombo("Faders", "faders", faderChoice(), {"off", "general", "horizontal", "vertical"});
        b.addBool("Scale", "scale", scale);
        b.addBool("All channels", "all", all_channels);
        b.addInt("Vertical fader length", "length", static_cast<int>(length), 40, 600);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    // solo is a choice of the moment: not saved with the patch
    bool savesProperty(const std::string& m) const { return m != "solo"; }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }

    // channels switched off and their gains, saved with the patch when "keep" is on
    void saveState(StateWriter& w) {
        w.msg("reset");
        for (const int h : off) w.msg("channel", Atoms{static_cast<float>(h), 0.0f});
        for (const auto& [h, db] : channel_db) w.msg("gain", Atoms{static_cast<float>(h), db});
    }
    // presets add the general gain and mute; no control outlet, so a recall sends nothing
    void savePreset(StateWriter& w) {
        saveState(w);
        w.msg("gain", {gain_db});
        w.msg("mute", {mute ? 1.0f : 0.0f});
    }

private:
    static std::vector<int> parseChannels(const std::string& text) {
        std::vector<int> list;
        int value = -1;
        for (const char c : text + " ") {
            if (c >= '0' && c <= '9') value = std::min(std::max(value, 0) * 10 + (c - '0'), kMaxHw);
            else if (value >= 0) {
                if (list.size() < static_cast<size_t>(kMaxPorts)) list.push_back(value);
                value = -1;
            }
        }
        return list;
    }

    // clamped as a float: converting an out-of-range value to int is undefined
    static int clampi(float v, int lo, int hi) {
        if (!(v > static_cast<float>(lo))) return lo;
        return v >= static_cast<float>(hi) ? hi : static_cast<int>(v);
    }

    static float clampDb(float db) { return db > kMinDb ? std::min(db, kMaxDb) : kMinDb; }

    // true when some meter moved enough to be drawn again
    bool updateMeters() {
        const float fall = kFallDbs * static_cast<float>(std::max(0.0, clock_gettimesince(meter_time))) / 1000.0f;
        meter_time = clock_getlogicaltime();
        bool moved_meter = false;
        for (size_t i = 0; i < level.size(); ++i) {
            float db = std::max(peak[i] > 1e-9f ? 20.0f * std::log10(peak[i]) : -200.0f, level[i] - fall);
            if (db < kMinDb) db = -200.0f;
            moved_meter = moved_meter || std::fabs(db - level[i]) > 0.2f;
            level[i] = db;
            if (peak[i] >= 0.999f) {                      // full scale
                moved_meter = moved_meter || clip[i] == 0;
                clip[i] = kClipTicks;
            } else if (clip[i] > 0) {
                moved_meter = moved_meter || --clip[i] == 0;
            }
            peak[i] = 0.0f;
        }
        return moved_meter;
    }

    // moves the meters and follows changes of the audio settings (the number of hardware channels)
    static void onGuiTick(GrAudioIo* self) {
        gramsci::StateLock lk(self->stateMutex());
        const bool dsp = pd_getdspstate() != 0;
        if (dsp != self->dsp_on) {
            self->dsp_on = dsp;
            self->repaint(gramsci::LAYER_MAIN);
        }
        const int n = self->hardwareCount();
        if (n != self->shown_hw) {
            self->shown_hw = n;
            self->autoSize();
            self->repaint(gramsci::LAYER_ALL);
        }
        if (self->sectionHeight() != self->shown_h || self->shownChannels().size() != self->shown_n) {   // new graph
            self->applySize();
            self->repaint(gramsci::LAYER_ALL);
        }
        if (self->expanded && self->meters && self->updateMeters()) self->repaint(gramsci::LAYER_MAIN);
        clock_delay(self->gui_clock, 50.0);
    }
};

#ifdef GR_DAC
extern "C" void setup_gr0x2edac_tilde(void) { GrAudioIo::registerClass("gr.dac~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL); }
extern "C" void setup_gr0x2edac0x7e(void) { setup_gr0x2edac_tilde(); }
#else
extern "C" void setup_gr0x2eadc_tilde(void) { GrAudioIo::registerClass("gr.adc~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL); }
extern "C" void setup_gr0x2eadc0x7e(void) { setup_gr0x2eadc_tilde(); }
#endif
