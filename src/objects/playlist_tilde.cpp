/**
 * @file playlist_tilde.cpp
 * @brief Native C++17 port of Max's [playlist~] using gramsci.hpp (Zero Lua dependency)
 *
 * Features (modeled directly on Max's [playlist~]):
 *  - Multi-clip vertical stack with:
 *      1. Left drag grip handle (2x5 dots) to reorder clips up/down interactively
 *      2. Play/Stop triangle button per clip
 *      3. Loop toggle circular arrows button per clip
 *      4. Rectified envelope waveform display per clip (cached on Layer 0!)
 *      5. Translucent dark filename badge overlay ("voice.wav", "bell.aiff", etc.)
 *      6. Translucent gold/amber selection range box + bright gold endpoint handles
 *      7. Live playhead cursor line during playback & scrubbing
 *  - Mouse Interactions on Waveform:
 *      - Click & drag on waveform: select sub-range [start .. end] to play/loop
 *      - Click & drag selection endpoint bar: adjust start or end independently
 *      - Single click (without drag): clear selection (reset to full clip 0..1)
 *      - Alt/Option + drag inside the selection: move it (horizontal) or change its width (vertical)
 *      - Shift + drag: audio scrubbing / preview at mouse cursor position!
 *  - Playback & I/O:
 *      - Inlet 1 (Hybrid Signal~ + Control):
 *          * Integer/Float (0..N-1 plays that clip; a negative number stops)
 *          * Signal~ (sample-accurate trigger when the signal changes to 0..N-1; a negative value stops)
 *          * Messages: stop, pause, resume, append <file...>, open <file...>, remove <idx>,
 *            clear, loop <0|1>, loop <idx> <0|1>, selection <idx> <start> <end>, speed <f>, guifps <f>, theme <name>
 *          * Appearance: theme, bgcolor, accentcolor, color, selectioncolor, textcolor
 *      - Outlet 1 (signal~): Left audio channel
 *      - Outlet 2 (signal~): Right audio channel
 *      - Outlet 3 (signal~): Normalized playback phase/progress (0.0 .. 1.0)
 *      - Outlet 4 (control): Outputs "done <idx> <filename>", "start <idx> <filename>",
 *                            "selection <idx> <start> <end>"
 */

#include "gramsci.hpp"
#include "gr_audiofile.h"
#include "gr_poly_player.h"
#include "gr_wav.h"
#include <deque>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>

namespace {

struct AudioClip {
    std::string filename;
    std::string fullpath;
    std::string source;              // as asked for (saved with the patch)
    float sample_rate = 48000.0f;
    int num_channels = 1;
    size_t num_frames = 0;
    std::vector<float> left;
    std::vector<float> right;
    std::vector<float> peaks; // 512 bins of rectified peak envelope (0.0 .. 1.0)

    bool loop = false;
    bool has_selection = false;
    float sel_start = 0.0f; // 0.0 .. 1.0
    float sel_end = 1.0f;   // 0.0 .. 1.0

    void computePeaks(size_t numBins = 512) {
        peaks.assign(numBins, 0.0f);
        if (num_frames == 0 || left.empty()) return;
        float globalMax = 0.001f;
        for (size_t b = 0; b < numBins; ++b) {
            size_t f0 = (b * num_frames) / numBins;
            size_t f1 = std::max(f0 + 1, ((b + 1) * num_frames) / numBins);
            f1 = std::min(f1, num_frames);
            float maxAmp = 0.0f;
            size_t step = std::max<size_t>(1, (f1 - f0) / 64);
            for (size_t f = f0; f < f1; f += step) {
                float v = std::fabs(left[f]);
                if (!right.empty() && f < right.size()) {
                    v = std::max(v, std::fabs(right[f]));
                }
                if (v > maxAmp) maxAmp = v;
            }
            peaks[b] = maxAmp;
            if (maxAmp > globalMax) globalMax = maxAmp;
        }
        // Normalize visual envelope so quiet files are still clearly visible
        float normScale = (globalMax > 0.01f) ? (1.0f / globalMax) : 1.0f;
        for (float& p : peaks) {
            p = std::clamp(std::pow(p * normScale, 0.85f), 0.0f, 1.0f);
        }
    }
};

// Portable WAV / AIFF / FLAC / OGG / MP3 loader + macOS CoreAudio fallback
bool loadAudioFile(const std::string& path, AudioClip& outClip) {
    int ch = 0, frames = 0;
    float sr = 48000.0f;
    std::vector<std::vector<float>> data;
    if (!gramsci::audiofile::loadAudioFileMultichannel(path, ch, frames, data, sr, 64)) return false;
    if (ch <= 0 || frames <= 0 || data.empty()) return false;
    outClip.sample_rate = sr;
    outClip.num_channels = std::min(ch, 2);
    outClip.num_frames = static_cast<size_t>(frames);
    outClip.left = std::move(data[0]);
    outClip.right = (ch > 1 && data.size() > 1) ? std::move(data[1]) : outClip.left;
    outClip.computePeaks();
    return true;
}

} // namespace

class PxPlaylistTilde : public gramsci::Object<PxPlaylistTilde> {
public:
    static constexpr float GRIP_W = 12.0f;          // drag handle that reorders the clips
    static constexpr float PLAY_X = 13.5f;
    static constexpr float LOOP_X = 33.0f;
    static constexpr float CTRL_STRIP_W = 55.0f;
    static constexpr float MAX_SPEED = 64.0f;

    enum class DragInteraction {
        None,
        ReorderClip,
        NewSelection,
        MoveSelStart,
        MoveSelEnd,
        MoveSelWindow,
        ScaleSelWindow,
        ScrubAudio
    };

    std::vector<std::shared_ptr<AudioClip>> clips;
    std::vector<std::string> missing;    // saved files that were not found

    // Default appearance colors:
    // color #5CE0A8, selectioncolor #A1F53C, bgcolor #333333, accentcolor #333137, textcolor #EEEEEE
    gramsci::Color c_bg{0x33, 0x33, 0x33, 255};     // bgcolor (#333333)
    gramsci::Color c_accent{0x33, 0x31, 0x37, 255}; // accentcolor (#333137)
    gramsci::Color c_wave{0x5C, 0xE0, 0xA8, 255};   // color (#5CE0A8)
    gramsci::Color c_sel{0xA1, 0xF5, 0x3C, 255};    // selectioncolor (#A1F53C)
    gramsci::Color c_text{0xEE, 0xEE, 0xEE, 255};   // textcolor (#EEEEEE)
    // Shades derived from the colors above; a theme sets them (empty: derived)
    std::optional<gramsci::Color> c_slot, c_outline, c_crest, c_playing, c_paused, c_stop, c_icon, c_handle, c_playhead;

    static bool alike(const gramsci::Color& a, const gramsci::Color& b) {
        const int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
        return dr * dr + dg * dg + db * db < 60 * 60;
    }

    void onTheme(const gramsci::theme::Theme& t) {
        c_bg = t.surface;
        c_accent = t.raised;
        c_wave = t.wave;
        c_text = t.text;
        // selection stands out from the waveform
        c_sel = alike(t.led, t.wave) ? t.text : t.led;
        c_slot = t.well;
        c_outline = t.border;
        c_crest = gramsci::Color::lerp(t.wave, t.text, 0.25f);
        c_playing = t.play;
        c_paused = t.pause;
        c_stop = t.rec;
        c_icon = t.textDim;
        c_handle = c_sel;
        c_playhead = t.playhead;
    }

    // Icon over a filled button: dark ink; with a theme, dark or light according to the button
    gramsci::Color inkOn(const gramsci::Color& fill) const {
        if (themeName().empty() || 0.299f * fill.r + 0.587f * fill.g + 0.114f * fill.b > 140.0f)
            return gramsci::Color(20, 24, 32);
        return gramsci::Color(250, 250, 252);
    }

    // Playback state (shared between control/UI and DSP performDsp)
    bool poly_mode = false;
    std::string default_env_text = "gate";
    std::string default_easing = "linear";
    gramsci::poly::EnvSpec default_env{};
    gramsci::poly::VoicePool poly_pool{};

    void refreshDefaultEnv() {
        const auto curve = gramsci::poly::parseCurve(default_easing);
        std::istringstream in(default_env_text);
        std::string name = "gate";
        float p1 = -1.0f, p2 = -1.0f;
        in >> name;
        if (!(in >> p1)) p1 = -1.0f;
        else if (!(in >> p2)) p2 = -1.0f;
        default_env = gramsci::poly::parseEnv(name, p1, p2, curve);
    }

    std::atomic<int> active_clip_idx{-1}; // -1 = stopped, 0..N-1 = active clip
    std::atomic<bool> is_playing{false};
    std::atomic<bool> is_paused{false};
    std::atomic<bool> is_scrubbing{false};
    std::atomic<double> playhead_frame{0.0};
    std::atomic<float> playback_speed{1.0f};
    std::atomic<float> scrub_target_norm{0.0f};
    std::atomic<bool> ui_dirty{false};        // state changed by the audio thread (signal trigger)
    bool default_loop = false;                // loop state of the clips loaded from now on
    std::atomic<bool> sr_comp{true};          // compensate clip sample rate vs host_sr
    enum ResampleMode { ResampleOff = 0, ResampleLoad = 1, ResampleAuto = 2 };
    int resample_mode = ResampleOff;
    float host_sr = 48000.0f;
    int prev_sig_trigger = 0;
    bool sig_trigger_initialized = false;

    // UI Drag & Selection state
    DragInteraction drag_mode = DragInteraction::None;
    int drag_clip_idx = -1;
    int drag_target_idx = -1;
    float drag_anchor_norm = 0.0f;
    float drag_init_sel_start = 0.0f;
    float drag_init_sel_end = 1.0f;
    float drag_start_x = 0.0f;
    float drag_start_y = 0.0f;
    bool drag_moved = false;

    // Clocks for playhead UI refresh & thread-safe "done" outlet notifications
    t_clock* ui_playhead_clock = nullptr;
    t_clock* done_notify_clock = nullptr;
    t_clock* async_clock = nullptr;
    std::atomic<int> pending_done_clip{-1};

    struct AsyncResult {
        bool is_load = true;
        int clip_idx = -1;
        std::string source;
        std::string resolved;
        std::shared_ptr<AudioClip> clip;
        float from_sr = 0.0f;
        float to_sr = 0.0f;
        bool ok = false;
    };
    std::mutex async_mtx_;
    std::deque<AsyncResult> async_done_;
    int async_pending_ = 0;             // jobs whose result has not been taken yet (Pd's thread)
    std::vector<std::thread> async_workers_;
    std::atomic<bool> async_alive_{true};

    ~PxPlaylistTilde() {
        async_alive_.store(false, std::memory_order_release);
        for (auto& th : async_workers_) {
            if (th.joinable()) th.join();
        }
        stopRenderWorker();     // before the members it draws from are destroyed
        if (ui_playhead_clock) clock_free(ui_playhead_clock);
        if (done_notify_clock) clock_free(done_notify_clock);
        if (async_clock) clock_free(async_clock);
    }

    void setup(const gramsci::ArgParser& parser) {
        float w = parser.getFloat("width w", 340.0f);
        float h = parser.getFloat("height h", 168.0f);
        setResizable(true, 180, 64);
        setSize(w, h);
        setGuiFps(parser.getFloat("guifps fps", 30.0f));

        useTheme(parser);
        // explicit colors win over the theme
        c_bg     = colorArg(parser, "bgcolor bg", c_bg);
        c_accent = colorArg(parser, "accentcolor accent", c_accent);
        c_wave   = colorArg(parser, "color wavecolor", c_wave);
        c_sel    = colorArg(parser, "selectioncolor selcolor", c_sel);
        c_text   = colorArg(parser, "textcolor", c_text);
        if (parser.has("bgcolor bg")) c_slot.reset();
        if (parser.has("accentcolor accent")) c_outline.reset();
        if (parser.has("color wavecolor")) c_crest.reset();
        if (parser.has("selectioncolor selcolor")) c_handle.reset();

        default_loop = parser.getBool("loop", false);
        sr_comp.store(parser.getBool("srcomp", true));
        {
            const std::string rm = parser.getString("resample", "off");
            resample_mode = (rm == "load") ? ResampleLoad : (rm == "auto") ? ResampleAuto : ResampleOff;
        }
        playback_speed.store(limitSpeed(parser.getFloat("speed pitch", 1.0f)));
        if (parser.hasFlag("poly")) {
            poly_mode = parser.getBool("poly", true);
        } else if (parser.has("mode")) {
            const std::string ms = parser.getString("mode");
            poly_mode = (ms == "poly") || (ms.empty() && parser.getFloat("mode", 0.0f) != 0.0f);
        }
        default_easing = parser.getText("easing curve reasing", "linear");
        if (default_easing.empty() || default_easing == "line") default_easing = "linear";
        default_env_text = parser.getText("env envelope", "gate");
        if (default_env_text.empty()) default_env_text = "gate";
        refreshDefaultEnv();

        ui_playhead_clock = clock_new(this, reinterpret_cast<t_method>(&PxPlaylistTilde::onPlayheadUiTick));
        done_notify_clock = clock_new(this, reinterpret_cast<t_method>(&PxPlaylistTilde::onDoneNotifyTick));
        async_clock = clock_new(this, reinterpret_cast<t_method>(&PxPlaylistTilde::onAsyncTick));

        // 3 Signal outlets (L~, R~, Phase~) + 1 Control outlet (done / selection notifications)
        createInlets(1);
        createDspOutlets(3, 1);

        // Load any positional file arguments passed in object box:
        // e.g. [playlist~ voice.wav bell.aiff stereo.wav @loop 1]
        for (const auto& v : parser.positional()) {
            // raw: the exact name, with the spaces and special characters typed as "my\ file.wav"
            if (!v.raw.empty()) appendFileInternal(v.raw, false);
        }

        clock_delay(ui_playhead_clock, 1000.0 / static_cast<double>(guiFps()));
    }

    // --- File Resolution & Loading ---

    std::string resolveAudioPath(const std::string& rawName) const {
        if (rawName.empty()) return "";
        if (rawName[0] == '/' && access(rawName.c_str(), R_OK) == 0) return rawName;

        // 1. Check relative to patch canvas directory
        if (canvas()) {
            std::string cdir = canvas_getdir(canvas())->s_name;
            std::string candidate = cdir + "/" + rawName;
            if (access(candidate.c_str(), R_OK) == 0) return candidate;

            // Also check ../referencias/pure-data/doc/sound/<name> and ../pure-data/doc/sound/<name>
            std::string refDocSound = cdir + "/../referencias/pure-data/doc/sound/" + rawName;
            if (access(refDocSound.c_str(), R_OK) == 0) return refDocSound;

            std::string docSound = cdir + "/../pure-data/doc/sound/" + rawName;
            if (access(docSound.c_str(), R_OK) == 0) return docSound;
        }

        // 2. Check Pd's search path via open_via_path
        char dirresult[MAXPDSTRING];
        char* nameresult = nullptr;
        const char* baseDir = canvas() ? canvas_getdir(canvas())->s_name : ".";
        int fd = open_via_path(baseDir, rawName.c_str(), "", dirresult, &nameresult, MAXPDSTRING, 1);
        if (fd >= 0) {
            sys_close(fd);
            return std::string(dirresult) + "/" + std::string(nameresult ? nameresult : rawName.c_str());
        }
        // 3. Pd's own sound files (voice.wav, bell.aiff...)
        std::vector<std::string> soundDirs;
        if (sys_libdir && sys_libdir->s_name) soundDirs.push_back(std::string(sys_libdir->s_name) + "/doc/sound/");
#ifdef __APPLE__
        soundDirs.push_back("/Applications/Pd.app/Contents/Resources/doc/sound/");
        soundDirs.push_back("/Applications/Pd-0.57-0.app/Contents/Resources/doc/sound/");
#endif
        for (const auto& dir : soundDirs) {
            const std::string candidate = dir + rawName;
            if (access(candidate.c_str(), R_OK) == 0) return candidate;
        }

        return "";
    }

    static std::string extractBasename(const std::string& p) {
        size_t pos = p.find_last_of("/\\");
        return (pos == std::string::npos) ? p : p.substr(pos + 1);
    }

    static bool resampleClip(AudioClip& clip, double target_sr) {
        if (clip.num_frames < 2 || !(clip.sample_rate > 0.0f) || !(target_sr > 0.0)) return false;
        if (std::fabs(static_cast<double>(clip.sample_rate) - target_sr) < 0.5) return true;
        std::vector<std::vector<float>> in(clip.num_channels == 1 ? 1 : 2);
        in[0] = clip.left;
        if (in.size() > 1) in[1] = clip.right;
        std::vector<std::vector<float>> out;
        if (!gramsci::resampleAudio(in, clip.sample_rate, target_sr, out) || out.empty()) return false;
        clip.left = std::move(out[0]);
        clip.right = (out.size() > 1) ? std::move(out[1]) : clip.left;
        clip.num_frames = clip.left.size();
        clip.sample_rate = static_cast<float>(target_sr);
        return true;
    }

    static void onAsyncTick(PxPlaylistTilde* x) { x->drainAsyncResults(); }

    void drainAsyncResults() {
        std::deque<AsyncResult> items;
        {
            std::lock_guard<std::mutex> lk(async_mtx_);
            items.swap(async_done_);
        }
        async_pending_ -= static_cast<int>(items.size());
        if (async_pending_ > 0) {
            clock_delay(async_clock, kAsyncPollMs);
        } else {                                       // all of them have finished
            for (auto& th : async_workers_)
                if (th.joinable()) th.join();
            async_workers_.clear();
        }
        if (items.empty()) return;
        for (auto& r : items) {
            if (!r.ok || !r.clip) {
                pd_error(&hdr.pd, "playlist~: failed to process audio file: %s", r.source.c_str());
                continue;
            }
            if (r.is_load) {
                clips.push_back(r.clip);
            } else if (r.clip_idx >= 0 && r.clip_idx < static_cast<int>(clips.size())) {
                clips[static_cast<size_t>(r.clip_idx)] = r.clip;
            }
            if (r.from_sr > 0.0f && r.to_sr > 0.0f && std::fabs(r.from_sr - r.to_sr) >= 0.5f) {
                t_atom a[2];
                SETFLOAT(&a[0], r.from_sr);
                SETFLOAT(&a[1], r.to_sr);
                outletAnything(3, gensym("resampled"), 2, a);
            }
            if (r.is_load) {
                t_atom a[4];
                SETSYMBOL(&a[0], gensym(r.source.c_str()));
                SETFLOAT(&a[1], static_cast<t_float>(r.clip->num_channels));
                SETFLOAT(&a[2], static_cast<t_float>(r.clip->num_frames));
                SETFLOAT(&a[3], static_cast<t_float>(r.clip->num_frames) / std::max(1.0f, r.clip->sample_rate) * 1000.0f);
                outletAnything(3, gensym("loaded"), 4, a);
            }
        }
        repaint(gramsci::LAYER_ALL);
    }

    // The threads never call Pd: this clock looks for their results. (They used to take sys_lock() to set it,
    // and deadlocked with the destructor, which waits for them with that lock held.)
    static constexpr double kAsyncPollMs = 10.0;
    void expectAsyncResult() {
        ++async_pending_;
        if (async_clock) clock_delay(async_clock, kAsyncPollMs);
    }

    void queueAsyncLoad(const std::string& fileArg, const std::string& resolved, float target_sr) {
        const bool lp = default_loop;
        expectAsyncResult();
        async_workers_.emplace_back([this, fileArg, resolved, target_sr, lp]() {
            AsyncResult res;
            res.is_load = true;
            res.source = fileArg;
            res.resolved = resolved;
            auto clip = std::make_shared<AudioClip>();
            bool decoded = false;
            try { decoded = loadAudioFile(resolved, *clip); } catch (const std::exception&) {}
            if (decoded) {
                res.from_sr = clip->sample_rate;
                res.to_sr = target_sr;
                if (target_sr > 0.0f && std::fabs(clip->sample_rate - target_sr) >= 0.5f) {
                    decoded = resampleClip(*clip, target_sr);
                }
            }
            if (decoded) {
                clip->fullpath = resolved;
                clip->source = fileArg;
                clip->filename = extractBasename(resolved);
                clip->loop = lp;
                res.clip = clip;
                res.ok = true;
            }
            if (async_alive_.load(std::memory_order_acquire)) {
                {
                    std::lock_guard<std::mutex> lk(async_mtx_);
                    async_done_.push_back(std::move(res));
                }
            }
        });
    }

    void queueAsyncResample(int idx, float target_sr) {
        if (idx < 0 || idx >= static_cast<int>(clips.size()) || !(target_sr > 0.0f)) return;
        auto src = clips[static_cast<size_t>(idx)];
        if (!src || std::fabs(src->sample_rate - target_sr) < 0.5f) return;
        expectAsyncResult();
        async_workers_.emplace_back([this, idx, src, target_sr]() {
            AsyncResult res;
            res.is_load = false;
            res.clip_idx = idx;
            res.source = src->source;
            res.from_sr = src->sample_rate;
            res.to_sr = target_sr;
            auto copy = std::make_shared<AudioClip>(*src);
            if (resampleClip(*copy, target_sr)) {
                res.clip = copy;
                res.ok = true;
            }
            if (async_alive_.load(std::memory_order_acquire)) {
                {
                    std::lock_guard<std::mutex> lk(async_mtx_);
                    async_done_.push_back(std::move(res));
                }
            }
        });
    }

    bool appendFileInternal(const std::string& fileArg, bool triggerRepaint = true) {
        std::string resolved = resolveAudioPath(fileArg);
        if (resolved.empty()) {
            pd_error(&hdr.pd, "playlist~: file not found: %s", fileArg.c_str());
            return false;
        }
        if (resample_mode != ResampleOff && triggerRepaint) {
            const float target = host_sr > 0.0f ? host_sr : 48000.0f;
            queueAsyncLoad(fileArg, resolved, target);
            return true;
        }
        auto clip = std::make_shared<AudioClip>();
        bool decoded = false;
        try { decoded = loadAudioFile(resolved, *clip); } catch (const std::exception&) {}     // out of memory
        if (!decoded) {
            pd_error(&hdr.pd, "playlist~: failed to decode audio file: %s", resolved.c_str());
            return false;
        }
        clip->fullpath = resolved;
        clip->source = fileArg;
        clip->filename = extractBasename(resolved);
        clip->loop = default_loop;
        clips.push_back(clip);
        if (triggerRepaint) repaint(gramsci::LAYER_ALL);
        return true;
    }

    // --- Layer 0: Static Background, Flat Clip Slots, Mirrored Center Waveforms & Filename Pills ---

    void drawBackground(gramsci::Graphics& g) {
        float w = static_cast<float>(width());
        float h = static_cast<float>(height());

        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, w, h, 5.0f);

        if (clips.empty()) {
            g.setColor(c_outline.value_or(c_accent));
            g.strokeRoundedRect(1, 1, w - 2, h - 2, 5.0f, 1.0f);
            g.setColor(c_text.withAlpha(0.6f));
            g.drawText("playlist~ (send 'append <file>')", 14.0f, h * 0.5f - 4.0f, w - 20.0f, 8.0f);
            return;
        }

        int n = static_cast<int>(clips.size());
        float rowH = h / static_cast<float>(n);
        float waveX0 = CTRL_STRIP_W;
        float waveW = std::max(10.0f, w - waveX0 - 4.0f);

        for (int i = 0; i < n; ++i) {
            float ry = i * rowH;
            float cy = ry + rowH * 0.5f;
            const auto& clip = clips[static_cast<size_t>(i)];

            // Flat rounded waveform slot container (like the uploaded screenshot)
            const gramsci::Color slotBg = c_slot.value_or(
                gramsci::Color::lerp(c_bg, gramsci::Color(16, 18, 24), lightBg() ? 0.07f : 0.35f));
            g.setColor(slotBg);
            g.fillRoundedRect(waveX0, ry + 2.0f, waveW, rowH - 4.0f, 4.0f);
            g.setColor(c_outline.value_or(c_accent).withAlpha(0.85f));
            g.strokeRoundedRect(waveX0, ry + 2.0f, waveW, rowH - 4.0f, 4.0f, 1.0f);

            // Center-Mirrored Waveform Envelope (filled semi-transparent body + bright upper/lower outlines)
            if (!clip->peaks.empty()) {
                float maxHalfH = std::max(3.0f, (rowH - 10.0f) * 0.5f);
                int cols = static_cast<int>(std::floor(waveW - 4.0f));
                float wxStart = waveX0 + 2.0f;

                // Subtle horizontal center line (0-crossing axis)
                g.setColor(c_wave.withAlpha(0.28f));
                g.drawLine(wxStart, cy, wxStart + cols, cy, 1.0f);

                gramsci::Path waveFill(wxStart, cy);
                gramsci::Path waveTop(wxStart, cy);
                gramsci::Path waveBot(wxStart, cy);

                // Top contour (left to right)
                for (int px = 0; px <= cols; ++px) {
                    float normX = static_cast<float>(px) / static_cast<float>(std::max(1, cols));
                    size_t bin = std::min(clip->peaks.size() - 1,
                                          static_cast<size_t>(normX * clip->peaks.size()));
                    float amp = clip->peaks[bin];
                    float pyTop = cy - amp * maxHalfH;
                    waveFill.lineTo(wxStart + px, pyTop);
                    if (px == 0) waveTop.moveTo(wxStart + px, pyTop);
                    else waveTop.lineTo(wxStart + px, pyTop);
                }

                // Bottom mirrored contour (right to left for closed polygon, left to right for stroke)
                for (int px = cols; px >= 0; --px) {
                    float normX = static_cast<float>(px) / static_cast<float>(std::max(1, cols));
                    size_t bin = std::min(clip->peaks.size() - 1,
                                          static_cast<size_t>(normX * clip->peaks.size()));
                    float amp = clip->peaks[bin];
                    float pyBot = cy + amp * maxHalfH;
                    waveFill.lineTo(wxStart + px, pyBot);
                }
                waveFill.close();

                for (int px = 0; px <= cols; ++px) {
                    float normX = static_cast<float>(px) / static_cast<float>(std::max(1, cols));
                    size_t bin = std::min(clip->peaks.size() - 1,
                                          static_cast<size_t>(normX * clip->peaks.size()));
                    float amp = clip->peaks[bin];
                    float pyBot = cy + amp * maxHalfH;
                    if (px == 0) waveBot.moveTo(wxStart + px, pyBot);
                    else waveBot.lineTo(wxStart + px, pyBot);
                }

                // Translucent blue interior fill
                g.setColor(c_wave.withAlpha(0.42f));
                g.fillPath(waveFill);

                // Crisp bright blue upper and lower mirrored contour strokes
                const gramsci::Color crestCol = c_crest.value_or(gramsci::Color::lerp(
                    c_wave, lightBg() ? gramsci::Color(16, 18, 24) : gramsci::Color(185, 215, 255), 0.38f));
                g.setColor(crestCol.withAlpha(0.95f));
                g.strokePath(waveTop, 1.25f);
                g.strokePath(waveBot, 1.25f);
            }

            // Flat Translucent Dark Pill + Filename Label Overlay
            std::string name = clip->filename;
            auto nameWidth = [&](const std::string& n) { return textWidth(n, 8.0f); };
            if (nameWidth(name) > waveW - 20.0f) {
                while (!name.empty() && nameWidth(name + "...") > waveW - 20.0f) {
                    do {        // whole UTF-8 characters
                        const unsigned char last = static_cast<unsigned char>(name.back());
                        name.pop_back();
                        if ((last & 0xC0) != 0x80) break;
                    } while (!name.empty());
                }
                name += "...";
            }
            float labelW = std::min(waveW - 10.0f, nameWidth(name) + 10.0f);
            float labelH = 13.0f;
            float labelX = waveX0 + 5.0f;
            float labelY = ry + 5.0f;

            g.setColor(c_bg.withAlpha(0.75f));
            g.fillRoundedRect(labelX, labelY, labelW, labelH, 3.0f);

            g.setColor(c_text.withAlpha(0.92f));
            g.drawText(name, labelX + 5.0f, labelY + 3.0f, labelW - 6.0f, 8.0f);
        }
    }

    // --- Layer 1: Flat Slider-Style Buttons (Play/Loop), Gold Selection Overlay & Playhead Cursor ---

    void draw(gramsci::Graphics& g) {
        if (clips.empty()) return;

        float w = static_cast<float>(width());
        float h = static_cast<float>(height());
        int n = static_cast<int>(clips.size());
        float rowH = h / static_cast<float>(n);
        float waveX0 = CTRL_STRIP_W;
        float waveW = std::max(10.0f, w - waveX0 - 4.0f);

        int curActive = active_clip_idx.load(std::memory_order_relaxed);
        bool playing = is_playing.load(std::memory_order_relaxed);
        bool paused = is_paused.load(std::memory_order_relaxed);
        bool scrubbing = is_scrubbing.load(std::memory_order_relaxed);
        double curFrame = playhead_frame.load(std::memory_order_relaxed);

        for (int i = 0; i < n; ++i) {
            float ry = i * rowH;
            float cy = ry + rowH * 0.5f;
            const auto& clip = clips[static_cast<size_t>(i)];
            const bool polyClipOn = poly_pool.isClipActive(i);
            bool isThisActive = poly_mode
                ? (polyClipOn || (i == curActive && scrubbing))
                : ((i == curActive) && (playing || scrubbing)) || polyClipOn;

            float btnSize = std::clamp(rowH - 8.0f, 14.0f, 18.0f);
            float iconSize = std::clamp(rowH - 10.0f, 11.0f, 16.0f);
            float iy = cy - iconSize * 0.5f;

            // 0. Reorder grip: 2 x 5 dots
            g.setColor(c_text.withAlpha(n > 1 ? 0.55f : 0.2f));
            const float dotGap = std::min(3.5f, (rowH - 4.0f) / 5.0f);
            for (int d = 0; d < 5; ++d) {
                const float dy = cy + (d - 2) * dotGap - 1.0f;
                g.fillEllipse(3.5f, dy, 2.0f, 2.0f);
                g.fillEllipse(7.5f, dy, 2.0f, 2.0f);
            }

            // 1. Linear Play / Stop icon (gr.buf~ style)
            float ix = PLAY_X + (btnSize - iconSize) * 0.5f;
            if (isThisActive && !paused) {
                g.setColor(c_stop.value_or(gramsci::Color(230, 60, 70, 255)));
                g.drawLucideIcon("square", ix, iy, iconSize, 1.4f, false);
            } else {
                g.setColor(c_playing.value_or(c_wave));
                g.drawLucideIcon("chevron-right", ix, iy, iconSize, 1.6f, false);
            }

            // 2. Linear Loop Toggle icon (gr.buf~ style)
            float lx = LOOP_X + (btnSize - iconSize) * 0.5f;
            const gramsci::Color loopOn = c_playing.value_or(c_wave);
            const gramsci::Color loopOff = c_icon.value_or(c_text).withAlpha(0.75f);
            g.setColor(clip->loop ? loopOn : loopOff);
            g.drawLucideIcon("repeat-2", lx, iy, iconSize, 1.4f, false);

            // 3. Selection Range Box + Bright Gold Endpoint Bars
            if (clip->has_selection) {
                float s0 = std::min(clip->sel_start, clip->sel_end);
                float s1 = std::max(clip->sel_start, clip->sel_end);
                float sx0 = waveX0 + 2.0f + s0 * (waveW - 4.0f);
                float sx1 = waveX0 + 2.0f + s1 * (waveW - 4.0f);
                float sw = std::max(2.0f, sx1 - sx0);

                // Translucent amber fill over waveform
                g.setColor(c_sel.withAlpha(0.32f));
                g.fillRoundedRect(sx0, ry + 3.0f, sw, rowH - 6.0f, 2.0f);

                // Bright gold left & right vertical endpoint handles (2px)
                const gramsci::Color handleCol = c_handle.value_or(gramsci::Color::lerp(
                    c_sel, lightBg() ? gramsci::Color(16, 18, 24) : gramsci::Color(255, 240, 180), 0.35f));
                g.setColor(handleCol);
                g.fillRoundedRect(sx0 - 1.0f, ry + 3.0f, 2.2f, rowH - 6.0f, 1.0f);
                g.fillRoundedRect(sx1 - 1.2f, ry + 3.0f, 2.2f, rowH - 6.0f, 1.0f);
            }

            // 4. Active Playhead Cursor Line(s)
            const gramsci::Color headCol = c_playhead.value_or(
                lightBg() ? gramsci::Color(20, 24, 32, 235) : gramsci::Color(255, 255, 255, 235));
            if (((!poly_mode && playing) || scrubbing) && i == curActive && clip->num_frames > 0) {
                float normPos = std::clamp(
                    static_cast<float>(curFrame / static_cast<double>(clip->num_frames)),
                    0.0f, 1.0f);
                float px = waveX0 + 2.0f + normPos * (waveW - 4.0f);
                g.setColor(headCol);
                g.drawLine(px, ry + 3.0f, px, ry + rowH - 3.0f, 1.5f);
            }
            if (clip->num_frames > 0) {
                for (const auto& v : poly_pool.voices) {
                    if (v.active.load(std::memory_order_relaxed) && !v.id.shadow &&
                        v.vis_clip.load(std::memory_order_relaxed) == i) {
                        const float normPos = std::clamp(v.vis_norm.load(std::memory_order_relaxed), 0.0f, 1.0f);
                        const float px = waveX0 + 2.0f + normPos * (waveW - 4.0f);
                        g.setColor(v.paused ? c_paused.value_or(c_sel) : headCol);
                        g.drawLine(px, ry + 3.0f, px, ry + rowH - 3.0f, 1.5f);
                    }
                }
            }
        }

        // 5. Visual feedback line when dragging a clip to reorder
        if (drag_mode == DragInteraction::ReorderClip && drag_target_idx >= 0 && drag_target_idx < n) {
            float targetY = drag_target_idx * rowH;
            g.setColor(c_sel);
            g.strokeRoundedRect(1.0f, targetY + 1.0f, w - 2.0f, rowH - 2.0f, 4.0f, 2.0f);
        }
    }

    // --- Mouse Interaction (Play, Loop, Reorder, Range Selection, Endpoint Drag, Shift-Scrub) ---

    void mousePressed(float x, float y, int, int mods) {
        if (clips.empty()) return;
        int n = static_cast<int>(clips.size());
        float rowH = static_cast<float>(height()) / static_cast<float>(n);
        int idx = std::clamp(static_cast<int>(y / rowH), 0, n - 1);
        auto& clip = clips[static_cast<size_t>(idx)];

        drag_clip_idx = idx;
        drag_start_x = x;
        drag_start_y = y;
        drag_moved = false;
        drag_mode = DragInteraction::None;

        // 0. Grip: drag the clip to another position
        if (x < GRIP_W) {
            drag_mode = DragInteraction::ReorderClip;
            drag_target_idx = idx;
            repaint(gramsci::LAYER_MAIN);
            return;
        }

        // 1. Flat Play / Stop Button
        if (x < LOOP_X - 1.0f) {
            if (poly_mode) {
                if (poly_pool.isClipActive(idx)) poly_pool.stopClipVoices(idx);
                else triggerClipInternal(idx);
            } else {
                int cur = active_clip_idx.load(std::memory_order_relaxed);
                bool playing = is_playing.load(std::memory_order_relaxed);
                if (cur == idx && playing) {
                    stopPlaybackInternal();
                } else {
                    triggerClipInternal(idx);
                }
            }
            repaint(gramsci::LAYER_MAIN);
            return;
        }

        // 2. Flat Loop Toggle Button
        if (x < CTRL_STRIP_W) {
            clip->loop = !clip->loop;
            repaint(gramsci::LAYER_MAIN);
            return;
        }

        // 4. Waveform Area (x >= CTRL_STRIP_W)
        float waveW = std::max(10.0f, static_cast<float>(width()) - CTRL_STRIP_W - 8.0f);
        float normX = std::clamp((x - (CTRL_STRIP_W + 2.0f)) / waveW, 0.0f, 1.0f);

        // Shift + Drag = Scrub Audio Preview!
        if (mods & 1) {
            drag_mode = DragInteraction::ScrubAudio;
            active_clip_idx.store(idx, std::memory_order_relaxed);
            scrub_target_norm.store(normX, std::memory_order_relaxed);
            playhead_frame.store(normX * static_cast<double>(clip->num_frames), std::memory_order_relaxed);
            is_scrubbing.store(true, std::memory_order_release);
            repaint(gramsci::LAYER_MAIN);
            return;
        }

        // Check if clicking near existing selection endpoints or inside selection with Alt/Option
        if (clip->has_selection) {
            float sx0 = CTRL_STRIP_W + 2.0f + clip->sel_start * waveW;
            float sx1 = CTRL_STRIP_W + 2.0f + clip->sel_end * waveW;

            if (std::fabs(x - sx0) <= 6.0f) {
                drag_mode = DragInteraction::MoveSelStart;
                return;
            }
            if (std::fabs(x - sx1) <= 6.0f) {
                drag_mode = DragInteraction::MoveSelEnd;
                return;
            }
            // Alt/Option + Drag inside selection: move whole selection window (horizontal) or scale width (vertical)
            // Alt is bit 2 in Pd Vanilla and bit 4 in PlugData
            const bool alt = (mods & (isPlugDataBackend() ? 4 : 2)) != 0;
            if (alt && normX >= clip->sel_start && normX <= clip->sel_end) {
                drag_mode = DragInteraction::MoveSelWindow;
                drag_anchor_norm = normX;
                drag_init_sel_start = clip->sel_start;
                drag_init_sel_end = clip->sel_end;
                return;
            }
        }

        // Default on waveform: start creating a new selection range (or single-click to deselect)
        drag_mode = DragInteraction::NewSelection;
        drag_anchor_norm = normX;
        drag_init_sel_start = clip->sel_start;
        drag_init_sel_end = clip->sel_end;
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (clips.empty() || drag_clip_idx < 0 || drag_clip_idx >= static_cast<int>(clips.size())) return;
        if (std::hypot(x - drag_start_x, y - drag_start_y) > 2.5f) {
            drag_moved = true;
        }

        auto& clip = clips[static_cast<size_t>(drag_clip_idx)];
        int n = static_cast<int>(clips.size());
        float rowH = static_cast<float>(height()) / static_cast<float>(n);
        float waveW = std::max(10.0f, static_cast<float>(width()) - CTRL_STRIP_W - 8.0f);
        float normX = std::clamp((x - (CTRL_STRIP_W + 2.0f)) / waveW, 0.0f, 1.0f);

        switch (drag_mode) {
            case DragInteraction::ReorderClip: {
                int newIdx = std::clamp(static_cast<int>(y / rowH), 0, n - 1);
                drag_target_idx = newIdx;
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            case DragInteraction::ScrubAudio: {
                scrub_target_norm.store(normX, std::memory_order_release);
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            case DragInteraction::MoveSelStart: {
                clip->sel_start = std::clamp(normX, 0.0f, std::max(0.0f, clip->sel_end - 0.005f));
                clip->has_selection = true;
                emitSelectionChanged(drag_clip_idx);
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            case DragInteraction::MoveSelEnd: {
                clip->sel_end = std::clamp(normX, std::min(1.0f, clip->sel_start + 0.005f), 1.0f);
                clip->has_selection = true;
                emitSelectionChanged(drag_clip_idx);
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            case DragInteraction::MoveSelWindow: {
                float span = drag_init_sel_end - drag_init_sel_start;
                float center = 0.5f * (drag_init_sel_start + drag_init_sel_end);
                float dxNorm = normX - drag_anchor_norm;
                float dyScale = (drag_start_y - y) * 0.004f; // Vertical drag widens/narrows!
                float newSpan = std::clamp(span + dyScale, 0.01f, 1.0f);
                float newCenter = std::clamp(center + dxNorm, newSpan * 0.5f, 1.0f - newSpan * 0.5f);
                clip->sel_start = newCenter - newSpan * 0.5f;
                clip->sel_end = newCenter + newSpan * 0.5f;
                clip->has_selection = true;
                emitSelectionChanged(drag_clip_idx);
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            case DragInteraction::NewSelection: {
                if (drag_moved) {
                    clip->sel_start = std::min(drag_anchor_norm, normX);
                    clip->sel_end = std::max(drag_anchor_norm, normX);
                    clip->has_selection = (clip->sel_end - clip->sel_start) > 0.005f;
                    emitSelectionChanged(drag_clip_idx);
                    repaint(gramsci::LAYER_MAIN);
                }
                break;
            }
            default:
                break;
        }
    }

    void mouseReleased(float, float, int) {
        if (clips.empty() || drag_clip_idx < 0 || drag_clip_idx >= static_cast<int>(clips.size())) {
            drag_mode = DragInteraction::None;
            return;
        }

        if (drag_mode == DragInteraction::ScrubAudio) {
            is_scrubbing.store(false, std::memory_order_release);
            repaint(gramsci::LAYER_MAIN);
        } else if (drag_mode == DragInteraction::ReorderClip) {
            if (drag_target_idx >= 0 && drag_target_idx < static_cast<int>(clips.size()) &&
                drag_target_idx != drag_clip_idx) {
                auto movedClip = clips[static_cast<size_t>(drag_clip_idx)];
                clips.erase(clips.begin() + drag_clip_idx);
                clips.insert(clips.begin() + drag_target_idx, movedClip);

                int cur = active_clip_idx.load(std::memory_order_relaxed);
                if (cur == drag_clip_idx) active_clip_idx.store(drag_target_idx);
                else if (drag_clip_idx < cur && drag_target_idx >= cur) active_clip_idx.store(cur - 1);
                else if (drag_clip_idx > cur && drag_target_idx <= cur) active_clip_idx.store(cur + 1);

                for (auto& v : poly_pool.voices) {
                    if (!v.active.load(std::memory_order_relaxed)) continue;
                    int vc = v.clip_idx;
                    if (vc == drag_clip_idx) vc = drag_target_idx;
                    else if (drag_clip_idx < vc && drag_target_idx >= vc) vc -= 1;
                    else if (drag_clip_idx > vc && drag_target_idx <= vc) vc += 1;
                    v.clip_idx = vc;
                    v.vis_clip.store(vc, std::memory_order_relaxed);
                    if (v.id.implicit_clip) v.id.num = vc;
                }

                repaint(gramsci::LAYER_ALL);
            } else {
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (drag_mode == DragInteraction::NewSelection && !drag_moved) {
            // Single click without drag -> Deselect all (reset to full clip 0..1)
            auto& clip = clips[static_cast<size_t>(drag_clip_idx)];
            clip->has_selection = false;
            clip->sel_start = 0.0f;
            clip->sel_end = 1.0f;
            emitSelectionChanged(drag_clip_idx);
            repaint(gramsci::LAYER_MAIN);
        }

        drag_mode = DragInteraction::None;
        drag_clip_idx = -1;
        drag_target_idx = -1;
    }

    // --- Playback Control & Messages ---

    void triggerClipInternal(int idx0) {
        if (idx0 < 0 || idx0 >= static_cast<int>(clips.size())) {
            stopPlaybackInternal();
            return;
        }
        const auto& clip = clips[static_cast<size_t>(idx0)];
        double startNorm = clip->has_selection ? clip->sel_start : 0.0;
        double endNorm   = clip->has_selection ? clip->sel_end   : 1.0;
        const float spd  = playback_speed.load(std::memory_order_relaxed);

        if (poly_mode) {
            poly_pool.trigger(gramsci::poly::VoiceId::clipButton(idx0), idx0, clip->num_frames,
                              static_cast<float>(startNorm), static_cast<float>(endNorm),
                              spd, clip->loop, 1.0f, default_env);
        } else {
            double initNorm = (spd >= 0.0f) ? startNorm : endNorm;
            active_clip_idx.store(idx0, std::memory_order_relaxed);
            playhead_frame.store(initNorm * static_cast<double>(clip->num_frames), std::memory_order_relaxed);
            is_paused.store(false, std::memory_order_relaxed);
            is_playing.store(true, std::memory_order_release);
        }

        // Emit "start <index> <filename>" on control outlet (Outlet 3)
        t_atom args[2];
        SETFLOAT(&args[0], static_cast<t_float>(idx0));
        SETSYMBOL(&args[1], gensym(clip->filename.c_str()));
        outletAnything(3, gensym("start"), 2, args);
    }

    void stopPlaybackInternal() {
        is_playing.store(false, std::memory_order_release);
        is_paused.store(false, std::memory_order_relaxed);
        is_scrubbing.store(false, std::memory_order_relaxed);
        poly_pool.stopAll();
    }

    void emitSelectionChanged(int idx0) {
        if (idx0 < 0 || idx0 >= static_cast<int>(clips.size())) return;
        const auto& clip = clips[static_cast<size_t>(idx0)];
        t_atom args[3];
        SETFLOAT(&args[0], static_cast<t_float>(idx0));
        SETFLOAT(&args[1], clip->has_selection ? clip->sel_start : 0.0f);
        SETFLOAT(&args[2], clip->has_selection ? clip->sel_end   : 1.0f);
        outletAnything(3, gensym("selection"), 3, args);
    }

    // Integer / Float trigger (0..N-1 plays that clip; a negative number stops playback)
    void onFloat(int, float f) {
        triggerClipInternal(static_cast<int>(std::round(f)));     // out of the list: stops
        repaint(gramsci::LAYER_MAIN);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        std::string sel = s ? s->s_name : "";

        if (sel == "stop") {
            if (argc >= 1 && !(argv[0].a_type == A_SYMBOL && std::string(atom_getsymbol(&argv[0])->s_name) == "all")) {
                poly_pool.stopVoice(gramsci::poly::VoiceId::fromAtom(argv[0]));
            } else {
                stopPlaybackInternal();
            }
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "stopclip" && argc >= 1) {
            poly_pool.stopClipVoices(static_cast<int>(atom_getfloat(&argv[0])));
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "pause") {
            if (argc >= 1) {
                poly_pool.setVoicePaused(gramsci::poly::VoiceId::fromAtom(argv[0]),
                                         argc >= 2 ? (atom_getfloat(&argv[1]) != 0.0f) : true);
            } else {
                is_paused.store(true, std::memory_order_release);
                poly_pool.setPausedAll(true);
            }
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "resume") {
            if (argc >= 1) {
                poly_pool.setVoicePaused(gramsci::poly::VoiceId::fromAtom(argv[0]), false);
            } else {
                is_paused.store(false, std::memory_order_release);
                poly_pool.setPausedAll(false);
            }
            repaint(gramsci::LAYER_MAIN);
        } else if ((sel == "voice" || sel == "voice_ms") && argc >= 2) {
            const bool in_ms = (sel == "voice_ms");
            const auto vid = gramsci::poly::VoiceId::fromAtom(argv[0]);
            const int cidx = static_cast<int>(atom_getfloat(&argv[1]));
            if (cidx >= 0 && cidx < static_cast<int>(clips.size())) {
                const auto& c = clips[static_cast<size_t>(cidx)];
                float s0 = c->has_selection ? c->sel_start : 0.0f;
                float s1 = c->has_selection ? c->sel_end   : 1.0f;
                float rate = playback_speed.load(std::memory_order_relaxed);
                int envIdx = 2;
                if (argc >= 3 && argv[2].a_type == A_FLOAT && (argc < 4 || argv[3].a_type != A_FLOAT)) {
                    rate = limitSpeed(atom_getfloat(&argv[2]));
                    envIdx = 3;
                } else if (argc >= 4 && argv[2].a_type == A_FLOAT && argv[3].a_type == A_FLOAT) {
                    const float dur_ms = (c->sample_rate > 0.0f)
                        ? (static_cast<float>(c->num_frames) / c->sample_rate) * 1000.0f
                        : 1.0f;
                    s0 = in_ms ? (dur_ms > 0.0f ? atom_getfloat(&argv[2]) / dur_ms : 0.0f) : atom_getfloat(&argv[2]);
                    s1 = in_ms ? (dur_ms > 0.0f ? atom_getfloat(&argv[3]) / dur_ms : 1.0f) : atom_getfloat(&argv[3]);
                    if (argc >= 5 && argv[4].a_type == A_FLOAT) {
                        rate = limitSpeed(atom_getfloat(&argv[4]));
                        envIdx = 5;
                    } else {
                        envIdx = 4;
                    }
                }
                int8_t inlineLoop = -1;
                const auto curve = gramsci::poly::parseCurve(default_easing);
                const auto env = gramsci::poly::parseEnvAtoms(argc, argv, envIdx, default_env, curve, &inlineLoop);
                poly_pool.trigger(vid, cidx, c->num_frames, s0, s1, rate, c->loop, 1.0f, env, inlineLoop);

                t_atom args[3];
                vid.toAtom(args[0]);
                SETFLOAT(&args[1], static_cast<t_float>(cidx));
                SETSYMBOL(&args[2], gensym(c->filename.c_str()));
                outletAnything(3, gensym("start"), 3, args);
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (sel == "rate" && argc >= 2) {
            poly_pool.setVoiceRate(gramsci::poly::VoiceId::fromAtom(argv[0]), limitSpeed(atom_getfloat(&argv[1])));
        } else if (sel == "gain" && argc >= 2) {
            poly_pool.setVoiceGain(gramsci::poly::VoiceId::fromAtom(argv[0]), std::max(0.0f, atom_getfloat(&argv[1])));
        } else if (sel == "vloop" && argc >= 1) {
            const auto vid = gramsci::poly::VoiceId::fromAtom(argv[0]);
            const bool lp = (argc >= 2) ? (atom_getfloat(&argv[1]) != 0.0f) : true;
            bool respawned = false;
            int cidx = 0;
            poly_pool.setVoiceLoop(vid, lp, 0, &respawned, &cidx);
            if (respawned && cidx >= 0 && cidx < static_cast<int>(clips.size())) {
                t_atom args[3];
                vid.toAtom(args[0]);
                SETFLOAT(&args[1], static_cast<t_float>(cidx));
                SETSYMBOL(&args[2], gensym(clips[static_cast<size_t>(cidx)]->filename.c_str()));
                outletAnything(3, gensym("start"), 3, args);
            }
            repaint(gramsci::LAYER_MAIN);
        } else if ((sel == "append" || sel == "add") && argc >= 1) {
            appendFiles(argc, argv);
        } else if (sel == "open" && argc >= 1) {
            clearClips();
            appendFiles(argc, argv);
        } else if (sel == "remove" && argc >= 1) {
            int idx = static_cast<int>(atom_getfloat(&argv[0]));
            if (idx >= 0 && idx < static_cast<int>(clips.size())) {
                // the playing clip keeps playing although its index moves
                const int cur = active_clip_idx.load();
                if (cur == idx) { is_playing.store(false); is_paused.store(false); is_scrubbing.store(false); active_clip_idx.store(-1); }
                else if (cur > idx) active_clip_idx.store(cur - 1);
                for (auto& v : poly_pool.voices) {
                    if (!v.active.load(std::memory_order_relaxed)) continue;
                    if (v.clip_idx == idx) v.active.store(false, std::memory_order_release);
                    else if (v.clip_idx > idx) {
                        v.clip_idx -= 1;
                        v.vis_clip.store(v.clip_idx, std::memory_order_relaxed);
                        if (v.id.implicit_clip) v.id.num = v.clip_idx;
                    }
                }
                const int done = pending_done_clip.load();
                if (done == idx) pending_done_clip.store(-1);
                else if (done > idx) pending_done_clip.store(done - 1);
                drag_mode = DragInteraction::None;
                drag_clip_idx = -1;
                clips.erase(clips.begin() + idx);
                repaint(gramsci::LAYER_ALL);
            }
        } else if (sel == "clear") {
            clearClips();
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "selection" && argc >= 1) {
            int idx = static_cast<int>(atom_getfloat(&argv[0]));
            if (idx >= 0 && idx < static_cast<int>(clips.size())) {
                auto& c = clips[static_cast<size_t>(idx)];
                if (argc >= 3 && argv[1].a_type == A_FLOAT && argv[2].a_type == A_FLOAT) {
                    float s0 = std::clamp(atom_getfloat(&argv[1]), 0.0f, 1.0f);
                    float s1 = std::clamp(atom_getfloat(&argv[2]), 0.0f, 1.0f);
                    c->sel_start = std::min(s0, s1);
                    c->sel_end = std::max(s0, s1);
                    c->has_selection = (c->sel_end - c->sel_start) > 0.001f &&
                                       (c->sel_start > 0.0f || c->sel_end < 1.0f);
                } else {
                    c->has_selection = false;
                    c->sel_start = 0.0f;
                    c->sel_end = 1.0f;
                }
                if (!restoringState()) emitSelectionChanged(idx);
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (setParam(sel, argc, argv)) {
            repaint(gramsci::LAYER_ALL);
        }
    }

    // Shared by messages and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        using gramsci::Color;
        if (sel == "set_env") {
            default_env_text = gramsci::atomsToText(argc, argv);
            if (default_env_text.empty()) default_env_text = "gate";
            refreshDefaultEnv();
            return true;
        }
        if (sel == "env" || sel == "envelope") {
            const auto vid = (argc >= 2) ? gramsci::poly::VoiceId::fromAtom(argv[0]) : gramsci::poly::VoiceId{};
            if (argc >= 2 && (argv[0].a_type == A_FLOAT ||
                              (argv[1].a_type == A_SYMBOL && poly_pool.isVoiceActive(vid)))) {
                const auto curve = gramsci::poly::parseCurve(default_easing);
                poly_pool.setVoiceEnv(vid, gramsci::poly::parseEnvAtoms(argc, argv, 1, default_env, curve));
            } else {
                default_env_text = gramsci::atomsToText(argc, argv);
                if (default_env_text.empty()) default_env_text = "gate";
                refreshDefaultEnv();
            }
            return true;
        }
        if (sel == "easing" || sel == "curve" || sel == "reasing") {
            default_easing = gramsci::atomsToText(argc, argv);
            if (default_easing.empty() || default_easing == "line") default_easing = "linear";
            refreshDefaultEnv();
            return true;
        }
        if (sel == "poly") {
            poly_mode = (argc == 0 || atom_getfloat(&argv[0]) != 0.0f);
            if (!poly_mode) poly_pool.stopAll();
            else is_playing.store(false, std::memory_order_release);
            return true;
        }
        if (argc < 1) return false;
        const float v = atom_getfloat(&argv[0]);
        if (sel == "mode") {
            const std::string sym = (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) ? argv[0].a_w.w_symbol->s_name : "";
            poly_mode = (sym == "poly") || (sym.empty() && v != 0.0f);
            if (!poly_mode) poly_pool.stopAll();
            else is_playing.store(false, std::memory_order_release);
        } else if (sel == "loop") {
            if (argc == 1 && argv[0].a_type == A_FLOAT) { // every clip, and the ones loaded later
                default_loop = v != 0.0f;
                for (auto& c : clips) c->loop = default_loop;
                poly_pool.setGlobalLoop(default_loop);
            } else if (argv[0].a_type == A_SYMBOL) {      // symbol voice ID: loop <voice_sym> [0|1]
                const auto vid = gramsci::poly::VoiceId::fromAtom(argv[0]);
                const bool lp = (argc >= 2) ? (atom_getfloat(&argv[1]) != 0.0f) : true;
                bool respawned = false;
                int cidx = 0;
                poly_pool.setVoiceLoop(vid, lp, 0, &respawned, &cidx);
                if (respawned && cidx >= 0 && cidx < static_cast<int>(clips.size())) {
                    t_atom args[3];
                    vid.toAtom(args[0]);
                    SETFLOAT(&args[1], static_cast<t_float>(cidx));
                    SETSYMBOL(&args[2], gensym(clips[static_cast<size_t>(cidx)]->filename.c_str()));
                    outletAnything(3, gensym("start"), 3, args);
                }
            } else if (argc >= 2) {
                const int idx = static_cast<int>(v);
                if (idx >= 0 && idx < static_cast<int>(clips.size()))
                    clips[static_cast<size_t>(idx)]->loop = atom_getfloat(&argv[1]) != 0.0f;
            }
        } else if (sel == "speed" || sel == "pitch") {
            if (argc >= 2) {
                poly_pool.setVoiceRate(gramsci::poly::VoiceId::fromAtom(argv[0]), limitSpeed(atom_getfloat(&argv[1])));
            } else {
                playback_speed.store(limitSpeed(v), std::memory_order_relaxed);
            }
        }
        else if (sel == "srcomp") sr_comp.store(argc == 0 ? !sr_comp.load() : (v != 0.0f));
        else if (sel == "resample") {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL) {
                const std::string rm = argv[0].a_w.w_symbol->s_name;
                resample_mode = (rm == "load") ? ResampleLoad : (rm == "auto") ? ResampleAuto : ResampleOff;
            } else if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                const int idx = static_cast<int>(v);
                if (idx >= 0 && idx <= 2) resample_mode = idx;
                else if (v >= 8000.0f) {
                    for (int i = 0; i < static_cast<int>(clips.size()); ++i) queueAsyncResample(i, v);
                }
            } else {
                const float target = host_sr > 0.0f ? host_sr : 48000.0f;
                for (int i = 0; i < static_cast<int>(clips.size()); ++i) queueAsyncResample(i, target);
            }
        }
        else if (sel == "guifps" || sel == "fps") { if (v > 0.0f) setGuiFps(v); }
        else if (sel == "bgcolor" || sel == "bg") { c_bg = Color::fromParam(argc, argv, c_bg); c_slot.reset(); }
        else if (sel == "accentcolor" || sel == "accent") {
            c_accent = Color::fromParam(argc, argv, c_accent);
            c_outline.reset();
        } else if (sel == "color" || sel == "wavecolor") { c_wave = Color::fromParam(argc, argv, c_wave); c_crest.reset(); }
        else if (sel == "selectioncolor" || sel == "selcolor") {
            c_sel = Color::fromParam(argc, argv, c_sel);
            c_handle.reset();
        } else if (sel == "textcolor") c_text = Color::fromParam(argc, argv, c_text);
        else return false;
        return true;
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        w.msg("clear");
        for (const auto& c : clips) w.msg("append", Atoms().s(c->source));
        for (const auto& name : missing) w.msg("append", Atoms().s(name));
        for (size_t i = 0; i < clips.size(); ++i) {
            const auto& c = clips[i];
            const float n = static_cast<float>(i);
            if (c->has_selection) w.msg("selection", {n, c->sel_start, c->sel_end});
            if (c->loop != default_loop) w.msg("loop", {n, c->loop ? 1.0f : 0.0f});
        }
    }
    void restoreState(const char* s, int argc, t_atom* argv) {
        if (std::string(s) == "append" && argc >= 1 && argv[0].a_type == A_SYMBOL) {
            const std::string name = atom_getsymbol(argv)->s_name;
            if (!appendFileInternal(name)) missing.push_back(name);   // stays saved
            return;
        }
        onAnything(0, gensym(s), argc, argv);
    }

    // ------------------------------------------------------------------ presets
    // the list of files, then the selection and loop of each clip
    void savePreset(StateWriter& w) {
        Atoms files;
        for (const auto& c : clips) files.s(c->source);
        for (const auto& name : missing) files.s(name);
        w.msg("clips", files);
        for (size_t i = 0; i < clips.size(); ++i) {
            const auto& c = clips[i];
            const float n = static_cast<float>(i);
            if (c->has_selection) w.msg("selection", {n, c->sel_start, c->sel_end});
            w.msg("loop", {n, c->loop ? 1.0f : 0.0f});
        }
    }
    void applyPreset(const char* s, int argc, t_atom* argv) {
        if (std::string(s) != "clips") { onAnything(0, gensym(s), argc, argv); return; }
        std::vector<std::string> wanted, now;
        for (int i = 0; i < argc; ++i) wanted.push_back(gramsci::AtomValue::fromAtom(argv[i]).raw);
        for (const auto& c : clips) now.push_back(c->source);
        for (const auto& name : missing) now.push_back(name);
        if (wanted != now) {                   // the same files are not loaded again (playback goes on)
            clearClips();
            for (const auto& name : wanted)
                if (!appendFileInternal(name)) missing.push_back(name);
        }
        for (auto& c : clips) {                // selections not in the preset are removed
            c->has_selection = false;
            c->sel_start = 0.0f;
            c->sel_end = 1.0f;
        }
    }
    void presetOutput() {
        for (int i = 0; i < static_cast<int>(clips.size()); ++i) emitSelectionChanged(i);
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Playback");
        b.addCombo("Mode", "mode", poly_mode ? 1 : 0, {"mono", "poly"});
        b.addBool("Loop all clips", "loop", default_loop);
        b.addFloat("Speed", "speed", playback_speed.load(), -MAX_SPEED, MAX_SPEED);
        b.addBool("SR compensation (@srcomp)", "srcomp", sr_comp.load());
        b.addCombo("Resample mode", "resample", resample_mode, {"off", "load", "auto"});
        b.addText("Envelope", "set_env", default_env_text.c_str());
        b.addText("Easing", "easing", default_easing.c_str());

        b.section("Appearance");
        themeProperty(b);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Slots and buttons", "accentcolor", c_accent.toHex().c_str());
        b.addColor("Waveform", "color", c_wave.toHex().c_str());
        b.addColor("Selection", "selectioncolor", c_sel.toHex().c_str());
        b.addColor("Text", "textcolor", c_text.toHex().c_str());
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (setParam(method, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    // --- Real-Time DSP Perform Routine (Lock-Free on Audio Thread) ---

    void dspInit(float sr, int) {
        host_sr = (sr > 0.0f) ? sr : 48000.0f;
        if (resample_mode == ResampleAuto) {
            for (int i = 0; i < static_cast<int>(clips.size()); ++i) queueAsyncResample(i, host_sr);
        }
    }

    void performDsp(int n, const float* const* ins, float* const* outs) {
        const float* trigIn = ins[0];
        float* outL = outs[0];
        float* outR = outs[1];
        float* outPhase = outs[2];

        for (int i = 0; i < n; ++i) {
            outL[i] = 0.0f;
            outR[i] = 0.0f;
            outPhase[i] = 0.0f;
        }

        // 1. Check incoming signal trigger changes (Max playlist~ signal trigger behavior)
        if (trigIn) {
            for (int i = 0; i < n; ++i) {
                int sigVal = static_cast<int>(std::round(trigIn[i]));
                if (!sig_trigger_initialized) {
                    prev_sig_trigger = sigVal;
                    sig_trigger_initialized = true;
                } else if (sigVal != prev_sig_trigger) {
                    prev_sig_trigger = sigVal;
                    if (sigVal < 0) {
                        is_playing.store(false, std::memory_order_relaxed);
                        poly_pool.stopAll();
                        ui_dirty.store(true, std::memory_order_release);
                    } else if (sigVal < static_cast<int>(clips.size())) {
                        int idx0 = sigVal;
                        const auto& c = clips[static_cast<size_t>(idx0)];
                        const float spd = playback_speed.load(std::memory_order_relaxed);
                        if (poly_mode) {
                            poly_pool.trigger(gramsci::poly::VoiceId::clipButton(idx0), idx0, c->num_frames,
                                              c->has_selection ? c->sel_start : 0.0f,
                                              c->has_selection ? c->sel_end   : 1.0f,
                                              spd, c->loop, 1.0f, default_env);
                        } else {
                            // backwards playback starts at the end of the range
                            double startNorm = spd >= 0.0f
                                ? (c->has_selection ? c->sel_start : 0.0f)
                                : (c->has_selection ? c->sel_end : 1.0f);
                            active_clip_idx.store(idx0, std::memory_order_relaxed);
                            playhead_frame.store(startNorm * static_cast<double>(c->num_frames), std::memory_order_relaxed);
                            is_paused.store(false, std::memory_order_relaxed);
                            is_playing.store(true, std::memory_order_relaxed);
                        }
                        ui_dirty.store(true, std::memory_order_release);
                    }
                }
            }
        }

        // 2. Mono playback & Shift-scrubbing
        int curIdx = active_clip_idx.load(std::memory_order_relaxed);
        bool playing = (!poly_mode) && is_playing.load(std::memory_order_acquire);
        bool paused = is_paused.load(std::memory_order_relaxed);
        bool scrubbing = is_scrubbing.load(std::memory_order_acquire);

        if (((playing && !paused) || scrubbing) && curIdx >= 0 && curIdx < static_cast<int>(clips.size())) {
            std::shared_ptr<AudioClip> clip = clips[static_cast<size_t>(curIdx)];
            if (clip && clip->num_frames >= 2) {
                const double totalFrames = static_cast<double>(clip->num_frames);
                const double startFrame = (clip->has_selection ? clip->sel_start : 0.0) * totalFrames;
                const double endFrame   = std::max(startFrame + 2.0, (clip->has_selection ? clip->sel_end : 1.0) * totalFrames);
                const double rangeLen   = std::max(1.0, endFrame - startFrame);

                double pos = playhead_frame.load(std::memory_order_relaxed);
                const double sr_scale = sr_comp.load(std::memory_order_relaxed) ? (clip->sample_rate / host_sr) : 1.0;
                const double srRatio = sr_scale * static_cast<double>(playback_speed.load(std::memory_order_relaxed));
                const double scrubTargetFrame = static_cast<double>(scrub_target_norm.load(std::memory_order_relaxed)) * totalFrames;

                for (int i = 0; i < n; ++i) {
                    if (!playing && !scrubbing) break;

                    double clampedPos = std::clamp(pos, 0.0, totalFrames - 1.001);
                    size_t idx0 = static_cast<size_t>(clampedPos);
                    size_t idx1 = std::min(clip->num_frames - 1, idx0 + 1);
                    float frac = static_cast<float>(clampedPos - static_cast<double>(idx0));

                    float sampL = clip->left[idx0] + frac * (clip->left[idx1] - clip->left[idx0]);
                    float sampR = clip->right[idx0] + frac * (clip->right[idx1] - clip->right[idx0]);

                    double distToEdge = std::min(pos - startFrame, endFrame - pos);
                    float edgeEnv = (distToEdge < 64.0 && distToEdge >= 0.0)
                        ? static_cast<float>(distToEdge / 64.0)
                        : 1.0f;

                    outL[i] += sampL * edgeEnv;
                    outR[i] += sampR * edgeEnv;
                    outPhase[i] = static_cast<float>(std::clamp((pos - startFrame) / rangeLen, 0.0, 1.0));

                    if (scrubbing) {
                        pos += (scrubTargetFrame - pos) * 0.008;
                    } else {
                        pos += srRatio;
                        if (srRatio >= 0.0 && pos >= endFrame) {
                            if (clip->loop) {
                                pos = startFrame + std::fmod(pos - startFrame, rangeLen);
                            } else {
                                playing = false;
                                is_playing.store(false, std::memory_order_release);
                                pending_done_clip.store(curIdx, std::memory_order_release);
                            }
                        } else if (srRatio < 0.0 && pos <= startFrame) {
                            if (clip->loop) {
                                pos = endFrame - std::fmod(endFrame - pos, rangeLen);
                            } else {
                                playing = false;
                                is_playing.store(false, std::memory_order_release);
                                pending_done_clip.store(curIdx, std::memory_order_release);
                            }
                        }
                    }
                }
                playhead_frame.store(pos, std::memory_order_relaxed);
            }
        }

        // 3. Polyphonic voice pool (independent clip, slice, rate and envelope per player ID)
        if (poly_mode || poly_pool.anyActive()) {
            uint64_t newestSeq = 0;
            for (const auto& v : poly_pool.voices) {
                if (v.active.load(std::memory_order_relaxed) && !v.id.shadow && v.order_seq >= newestSeq) {
                    newestSeq = v.order_seq;
                }
            }

            for (auto& v : poly_pool.voices) {
                if (!v.active.load(std::memory_order_acquire)) continue;
                if (v.paused && !v.releasing) continue;

                const int cidx = v.clip_idx;
                if (cidx < 0 || cidx >= static_cast<int>(clips.size())) {
                    v.active.store(false, std::memory_order_release);
                    continue;
                }
                std::shared_ptr<AudioClip> clip = clips[static_cast<size_t>(cidx)];
                if (!clip || clip->num_frames < 2) {
                    v.active.store(false, std::memory_order_release);
                    continue;
                }

                const int sz = static_cast<int>(clip->num_frames);
                const double totalFrames = static_cast<double>(sz);
                const double sStart = static_cast<double>(v.norm_start) * totalFrames;
                const double sEnd   = std::max(sStart + 2.0, static_cast<double>(v.norm_end) * totalFrames);
                const double rangeLen = std::max(1.0, sEnd - sStart);
                const int iS0 = std::clamp(static_cast<int>(sStart), 0, sz - 1);
                const int iS1 = std::clamp(static_cast<int>(std::ceil(sEnd)), iS0 + 1, sz);
                const double sr_scale = sr_comp.load(std::memory_order_relaxed) ? (clip->sample_rate / host_sr) : 1.0;
                const double step = sr_scale * static_cast<double>(v.rate);
                const double absStep = std::fabs(step);
                const bool isLead = (!scrubbing && v.order_seq == newestSeq && !v.id.shadow);
                double pos = v.pos;

                for (int i = 0; i < n; ++i) {
                    if (!v.releasing) {
                        if (step >= 0.0 && pos >= sEnd) {
                            if (v.loop) {
                                pos = sStart + std::fmod(pos - sStart, rangeLen);
                            } else {
                                v.active.store(false, std::memory_order_release);
                                poly_pool.pushDone(v.id, cidx);
                                break;
                            }
                        } else if (step < 0.0 && pos <= sStart) {
                            if (v.loop) {
                                pos = sEnd - std::fmod(sEnd - pos, rangeLen);
                            } else {
                                v.active.store(false, std::memory_order_release);
                                poly_pool.pushDone(v.id, cidx);
                                break;
                            }
                        }
                    } else {
                        pos = std::clamp(pos, 0.0, totalFrames - 1.001);
                    }

                    const double distStart = (step >= 0.0) ? (pos - sStart) : (sEnd - pos);
                    const double distEnd   = (step >= 0.0) ? (sEnd - pos)   : (pos - sStart);
                    const float u = static_cast<float>(std::clamp(distStart / rangeLen, 0.0, 1.0));
                    float envGain = gramsci::poly::evalEnv(v.env, u, std::max(0.0, distStart),
                                                           std::max(0.0, distEnd), absStep, host_sr, v.loop) * v.gain;
                    if (v.releasing) {
                        envGain *= static_cast<float>(v.rel_left) / static_cast<float>(std::max(1, v.rel_total));
                        if (--v.rel_left <= 0) {
                            v.active.store(false, std::memory_order_release);
                            break;
                        }
                    }

                    const float sampL = gramsci::poly::sampleFloatBuf(clip->left.data(), sz, pos, iS0, iS1, v.loop);
                    const float sampR = gramsci::poly::sampleFloatBuf(clip->right.data(), sz, pos, iS0, iS1, v.loop);
                    outL[i] += sampL * envGain;
                    outR[i] += sampR * envGain;
                    if (isLead) outPhase[i] = u;

                    if (!v.paused) pos += step;
                }

                v.pos = pos;
                v.vis_norm.store(static_cast<float>(std::clamp(pos / totalFrames, 0.0, 1.0)), std::memory_order_relaxed);
            }
        }
    }

private:
    bool lightBg() const { return c_bg.r * 3 + c_bg.g * 6 + c_bg.b > 1500; }

    static float limitSpeed(float v) { return std::isfinite(v) ? std::clamp(v, -MAX_SPEED, MAX_SPEED) : 1.0f; }

    void appendFiles(int argc, t_atom* argv) {
        for (int i = 0; i < argc; ++i)
            if (argv[i].a_type == A_SYMBOL) appendFileInternal(atom_getsymbol(&argv[i])->s_name, false);
        repaint(gramsci::LAYER_ALL);
    }

    void clearClips() {
        stopPlaybackInternal();
        active_clip_idx.store(-1);
        pending_done_clip.store(-1);
        drag_mode = DragInteraction::None;
        drag_clip_idx = -1;
        clips.clear();
        missing.clear();
    }

    static void onPlayheadUiTick(PxPlaylistTilde* self) {
        if (self->ui_dirty.exchange(false, std::memory_order_acq_rel)) self->repaint(gramsci::LAYER_MAIN);
        const bool hasPolyDone = self->poly_pool.done_read.load(std::memory_order_acquire) !=
                                 self->poly_pool.done_write.load(std::memory_order_acquire);
        int doneIdx = self->pending_done_clip.exchange(-1, std::memory_order_acq_rel);
        if (doneIdx >= 0 || hasPolyDone) {
            if (doneIdx >= 0) self->pending_done_clip.store(doneIdx, std::memory_order_release);
            clock_delay(self->done_notify_clock, 0);
            self->repaint(gramsci::LAYER_MAIN);
        } else if (self->is_playing.load(std::memory_order_relaxed) ||
                   self->is_scrubbing.load(std::memory_order_relaxed) ||
                   self->poly_pool.anyActive()) {
            self->repaint(gramsci::LAYER_MAIN);
        }
        clock_delay(self->ui_playhead_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }

    static void onDoneNotifyTick(PxPlaylistTilde* self) {
        gramsci::StateLock lk(self->stateMutex());
        bool any = false;
        int doneIdx = self->pending_done_clip.exchange(-1, std::memory_order_acq_rel);
        if (doneIdx >= 0 && doneIdx < static_cast<int>(self->clips.size())) {
            t_atom args[2];
            SETFLOAT(&args[0], static_cast<t_float>(doneIdx));
            SETSYMBOL(&args[1], gensym(self->clips[static_cast<size_t>(doneIdx)]->filename.c_str()));
            self->outletAnything(3, gensym("done"), 2, args);
            any = true;
        }
        gramsci::poly::DoneEvent ev{};
        while (self->poly_pool.popDone(ev)) {
            if (ev.clip_idx < 0 || ev.clip_idx >= static_cast<int>(self->clips.size())) continue;
            const char* fname = self->clips[static_cast<size_t>(ev.clip_idx)]->filename.c_str();
            if (ev.id.implicit_clip) {
                t_atom args[2];
                SETFLOAT(&args[0], static_cast<t_float>(ev.clip_idx));
                SETSYMBOL(&args[1], gensym(fname));
                self->outletAnything(3, gensym("done"), 2, args);
            } else {
                t_atom args[3];
                ev.id.toAtom(args[0]);
                SETFLOAT(&args[1], static_cast<t_float>(ev.clip_idx));
                SETSYMBOL(&args[2], gensym(fname));
                self->outletAnything(3, gensym("done"), 3, args);
            }
            any = true;
        }
        if (any) self->repaint(gramsci::LAYER_MAIN);
    }
};

extern "C" void setup_gr0x2eplaylist0x7e(void) {
    PxPlaylistTilde::registerClass("gr.playlist~", true);
}

// Pd >= 0.51 replaces "~" with "_tilde" in the name of the setup function
extern "C" void setup_gr0x2eplaylist_tilde(void) {
    setup_gr0x2eplaylist0x7e();
}

// alternative entry point (name without the mangling of "." and "~")
extern "C" void gr_playlist_tilde_setup(void) {
    setup_gr0x2eplaylist0x7e();
}
