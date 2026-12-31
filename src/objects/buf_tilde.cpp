/**
 * @file buf_tilde.cpp
 * @brief gr.buf~ - memory buffer managing multi-channel arrays with waveform view,
 *                     snake~ multichannel compatible recording & playback, audio file loading,
 *                     multi-channel range selection with Shift-drag move, zoom scrollbar with
 *                     page-by-page follow during playback, channel scrollbar and channel marks
 *                     for many channels, and low-CPU fps control.
 */

#include "gramsci.hpp"
#include "gr_transport.h"
#include "gr_poly_player.h"
#include "gr_buffer.h"
#include "gr_audiofile.h"
#include "gr_wavwrite.h"
#include "gr_wav.h"
#include <deque>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <unistd.h>

namespace {

constexpr int kMaxChannels = 128;

bool loadAudioFileMultichannel(const std::string& path,
                               int& outNumChannels,
                               int& outNumFrames,
                               std::vector<std::vector<float>>& outChannels,
                               float& outSampleRate,
                               gramsci::adm::AdmScene* outAdm = nullptr) {
    return gramsci::audiofile::loadAudioFileMultichannel(
        path, outNumChannels, outNumFrames, outChannels, outSampleRate, kMaxChannels, outAdm);
}

} // namespace

class GrBuf : public gramsci::Object<GrBuf> {
public:
    enum class DragMode {
        None,
        SeekTrack,
        NewSelection,
        MoveSelStart,
        MoveSelEnd,
        MoveSelWindow,
        ZoomStart,       // zoom scrollbar: left handle, right handle and thumb
        ZoomEnd,
        ZoomPan,
        SeekWave,        // plain drag on the waveform: moves the playback ruler
        LaneStart,       // channel scrollbar: top handle, bottom handle and thumb
        LaneEnd,
        LanePan,
        MarkRange        // drag along the channel strip: marks a range of channels
    };

    enum { KEYNAME = 101, LUAKEYS = 102 };

    std::string prefix = "buf";
    int channels = 1;
    int buffer_size = 48000;
    float sr = 48000.0f;
    float file_sr = 0.0f;
    enum ResampleMode { ResampleOff = 0, ResampleLoad = 1, ResampleAuto = 2 };
    int resample_mode = ResampleOff;
    std::atomic<bool> sr_comp{true};
    t_clock* async_clock = nullptr;
    struct AsyncJobResult {
        bool is_load = true;
        std::string fname;
        std::vector<std::vector<float>> chData;
        gramsci::adm::AdmScene adm;
        float from_sr = 0.0f;
        float to_sr = 0.0f;
        bool ok = false;
    };
    gramsci::adm::AdmScene adm_scene;
    std::mutex async_mtx_;
    std::deque<AsyncJobResult> async_done_;
    int async_pending_ = 0;             // jobs whose result has not been taken yet (Pd's thread)
    std::vector<std::thread> async_workers_;
    std::atomic<bool> async_alive_{true};
    std::atomic<bool> resample_busy_{false};
    bool expanded = false;
    bool dark_theme = true;
    bool transport = false;   // optional transport bar (expanded view only)
    float compact_height = 26.0f;
    float expanded_height = 80.0f;
    float fontsize = 9.0f;
    float fps = 30.0f;

    // Feature enablement
    bool enable_rec = false;
    bool enable_play = false;

    // Multi-channel selection
    std::string opened_file;     // saved with the patch
    bool has_selection = false;
    float sel_start = 0.0f; // 0.0 .. 1.0 (normalized)
    float sel_end = 1.0f;   // 0.0 .. 1.0 (normalized)

    // Zoom: the waveform shows [view_start, view_end] (normalized). The user picks the window (zoom
    // scrollbar or message); during playback the view moves to other windows of the same size
    bool zoombar = true;         // scrollbar in the transport bar (shown with it unless turned off)
    bool ext_heads = false;      // draw rulers of external gr.play~ / gr.rec~ on this waveform (default off)
    double view_start = 0.0;
    double view_end = 1.0;
    double page_len = 1.0;       // window size chosen by the user
    double home_start = 0.0;     // window start chosen by the user (saved with the patch)

    // Channel view: the lanes on screen. With more than kLanesPerPage channels the view starts on the
    // first page and the vertical scrollbar chooses the window; "all" shows every channel. The
    // selection view shows the channels marked when it was entered and zooms into the time selection
    static constexpr int kLanesPerPage = 8;
    bool all_lanes = false;
    int lane_first = 0;                  // window chosen by the user (0-based)
    int lane_count = kLanesPerPage;
    std::set<int> marks;                 // marked channels (0-based); playback ignores them
    int mark_anchor = -1;                // start of a Shift range
    bool sel_view = false;
    std::vector<int> sel_lanes;          // channels of the selection view (empty: no channel filter)
    struct TimeView { double start, end, len, home; };
    std::optional<TimeView> sel_back;    // time view to come back to when leaving the selection view
    std::set<int> drag_marks;            // marks before the drag along the channel strip
    float drag_anchor_y = 0.0f;
    int drag_init_first = 0, drag_init_count = 0;

    // Keyboard modifier tracking (Vanilla + PlugData)
    bool shift_down = false;
    bool ctrl_down = false;      // selection modifier outside macOS

    // the playback ruler placed by a click or a seek stays on screen while stopped
    bool cursor_on = false;

    // Double-click detection
    std::chrono::steady_clock::time_point last_click_time{};
    float last_click_x = -1.0f;
    float last_click_y = -1.0f;
    std::chrono::steady_clock::time_point last_bar_click_time{};   // zoom scrollbar
    float last_bar_click_x = -1.0f;
    float last_bar_click_y = -1.0f;

    // Mouse drag state
    DragMode drag_mode = DragMode::None;
    float drag_anchor_x = 0.0f;
    float drag_press_px = 0.0f;
    bool last_click_select = false;   // a double click needs both clicks with the same modifier
    float drag_init_start = 0.0f;
    float drag_init_end = 0.0f;
    double drag_init_zoom_start = 0.0;
    double drag_init_zoom_end = 1.0;
    bool drag_moved = false;

    std::vector<std::string> channel_names;
    std::vector<t_garray*> arrays;
    std::vector<t_symbol*> array_syms;   // the actual Pd array name of each channel (published to the registry)

    // Shared buffer registry (gr_buffer.h): gr.play~, gr.rec~ and other readers find this object by name
    std::shared_ptr<gramsci::buffer::Node> node_;
    bool global_name = false;            // @global 1: the name is not prefixed with this patch's $0
    uint64_t ext_seen_ = 0;              // frames written by another recorder that the picture already has

    // Audio files (own WAV writer, no soundfiler)
    gramsci::wavwrite::WriteJobs write_jobs_;
    std::string write_folder;
    bool write_overwrite = false;
    gramsci::wavwrite::Format write_fmt = gramsci::wavwrite::Format::Pcm24;

    // Recording state
    std::atomic<bool> recording{false};
    std::atomic<uint32_t> rec_pos{0};
    std::atomic<bool> loop_rec{false};     // circular recording: the write head wraps instead of stopping
    std::atomic<bool> rec_wrapped{false};  // the head wrapped at least once in this take
    std::atomic<bool> dirty{false};
    std::atomic<bool> notify_rec_done{false};

    // Playback state
    bool poly_mode = false;
    std::string default_env_text = "gate";
    std::string default_easing = "linear";
    gramsci::poly::EnvSpec default_env{};
    gramsci::poly::VoicePool poly_pool{};

    std::atomic<bool> playing{false};
    std::atomic<bool> paused{false};
    std::atomic<double> play_pos{0.0};
    std::atomic<float> play_speed{1.0f};
    std::atomic<bool> play_loop{false};
    std::atomic<bool> notify_play_done{false};
    std::atomic<bool> scrub_active{false};
    std::atomic<double> scrub_target{0.0};
    std::atomic<bool> play_seek_pending{false};
    std::atomic<double> play_seek_to{0.0};
    double dsp_play_pos_ = 0.0;
    double scrub_s1_ = 0.0, scrub_env_ = 0.0, play_env_ = 0.0;
    double xfade_p_ = 0.0, xfade_ = 0.0, xfade_step_ = 0.0;
    bool was_scrub_ = false;

    void setPlayPosJump(double target) {
        play_seek_to.store(target, std::memory_order_relaxed);
        play_seek_pending.store(true, std::memory_order_release);
        scrub_target.store(target, std::memory_order_relaxed);
        play_pos.store(target, std::memory_order_release);
    }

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

    // Audio buses (@send~ @receive~ @throw~ @catch~): each one is a real Pd object, kept outside any
    // patch and inserted in the DSP chain by dspSetup(), so it pairs with its usual counterpart
    enum Bus { BusSend, BusReceive, BusThrow, BusCatch, kNumBuses };
    std::string bus_name[kNumBuses];
    t_pd* bus_obj[kNumBuses] = {};
    int bus_channels = 0;        // channel count the buses and the DSP chain were built for
    bool ready = false;          // setup finished: changes must now rebuild the DSP chain

    // DSP state (set during dspSetup)
    struct Source { const t_sample* vec = nullptr; int nch = 0; };
    int dsp_ch = 0;
    Source src_inlet, src_receive, src_catch;
    t_sample* out_vec_ = nullptr;
    std::vector<t_sample> mix_, play_;   // recording mix and playback, dsp_ch vectors each

    // Animation / UI throttling clock
    t_clock* anim_clock = nullptr;
    std::atomic<bool> anim_clock_running{false};

    // Colors
    gramsci::Color c_bg, c_border, c_wave, c_text, c_grid, c_header, c_rec, c_play, c_pause, c_sel, c_head, c_rechead;
    gramsci::Color c_bar{0, 0, 0};                 // transport bar
    std::optional<gramsci::Color> c_bar_ink;       // its icons and readout (empty: the text color)
    // cursors drawn over the waveform, when a theme repeats its color (empty: c_head, c_rec)
    std::optional<gramsci::Color> c_play_cursor, c_rec_cursor;

    gramsci::Color barInk() const { return c_bar_ink.value_or(c_text); }

    static bool alike(const gramsci::Color& a, const gramsci::Color& b) {
        const int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
        return dr * dr + dg * dg + db * db < 60 * 60;
    }

    // The waveform plane is the theme's well; the header and the transport bar take its surface
    void onTheme(const gramsci::theme::Theme& t) {
        const gramsci::transport::Look look = gramsci::transport::lookFrom(t);
        dark_theme = t.dark();
        c_bg = t.well;
        c_header = t.surface;
        c_border = t.border;
        c_grid = t.grid;
        c_wave = t.wave;
        c_text = t.text;
        c_rec = look.rec;
        c_play = look.play;
        c_pause = look.pause;
        c_bar = look.bar;
        c_bar_ink = look.icon;
        c_head = look.head;
        c_rechead = look.rechead;
        // selection and record cursor must stand out from the waveform
        c_sel = alike(t.led, t.wave) ? t.text : t.led;
        c_play_cursor.reset();
        c_rec_cursor.reset();
    }

    int expected_w = 0, expected_h = 0;

    ~GrBuf() {
        async_alive_.store(false, std::memory_order_release);
        for (auto& th : async_workers_) {
            if (th.joinable()) th.join();
        }
        if (async_clock) {
            clock_free(async_clock);
            async_clock = nullptr;
        }
        if (node_) {
            node_->releaseWriter(this);
            gramsci::buffer::releaseNode(node_);
            node_.reset();
        }
        freeBuses();     // Pd suspends DSP while deleting a signal object
        if (watch_clock) {
            clock_free(watch_clock);
            watch_clock = nullptr;
        }
        if (anim_clock) {
            clock_free(anim_clock);
            anim_clock = nullptr;
        }
    }

    int ctrlOutletIdx() const {
        return enable_play ? 1 : 0;
    }

    bool canRecord() const { return enable_rec || !bus_name[BusReceive].empty() || !bus_name[BusCatch].empty(); }
    bool canPlay() const { return enable_play || !bus_name[BusSend].empty() || !bus_name[BusThrow].empty(); }

    // ------------------------------------------------------------------ Audio buses
    static const char* busClass(int k) {
        static const char* const names[kNumBuses] = {"send~", "receive~", "throw~", "catch~"};
        return names[k];
    }

    std::string realizeName(const std::string& name) const {
        if (name.empty() || !canvas()) return name;
        return canvas_realizedollar(canvas(), gensym(name.c_str()))->s_name;
    }

    void createBus(int k) {
        if (bus_name[k].empty() || !canvas()) return;
        t_atom a[2];
        SETSYMBOL(&a[0], gensym(bus_name[k].c_str()));
        SETFLOAT(&a[1], static_cast<t_float>(channels));
        canvas_setcurrent(canvas());   // send~ and catch~ take the block size from the current canvas
        pd_typedmess(&pd_objectmaker, gensym(busClass(k)), (k == BusSend || k == BusCatch) ? 2 : 1, a);
        t_pd* obj = pd_newest();
        canvas_unsetcurrent(canvas());
        if (obj && std::string(class_getname(*obj)) == busClass(k)) bus_obj[k] = obj;
        else pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: could not create %s %s", busClass(k), bus_name[k].c_str());
    }

    void freeBus(int k) {
        if (bus_obj[k]) pd_free(bus_obj[k]);
        bus_obj[k] = nullptr;
    }

    void createBuses() {
        for (int k = 0; k < kNumBuses; ++k) createBus(k);
        bus_channels = channels;
    }

    void freeBuses() {
        for (int k = 0; k < kNumBuses; ++k) freeBus(k);
    }

    // Sets or clears (empty name) one bus. Pd thread only.
    void setBus(int k, const std::string& raw) {
        const std::string name = realizeName(raw);
        if (name == bus_name[k]) return;
        const int state = canvas_suspend_dsp();
        freeBus(k);
        bus_name[k] = name;
        createBus(k);
        if (!canPlay()) { playing.store(false); paused.store(false); }
        if (!canRecord()) recording.store(false);
        canvas_resume_dsp(state);
        repaint(gramsci::LAYER_ALL);
    }

    // The signal buffers depend on the channel count: rebuild buses and DSP chain when it changes
    void checkChannels() {
        if (!ready || channels == bus_channels) return;
        const int state = canvas_suspend_dsp();
        freeBuses();
        createBuses();
        canvas_resume_dsp(state);
    }

    // ------------------------------------------------------------------ Path resolver
    std::string resolveAudioPath(const std::string& rawName) const {
        if (rawName.empty()) return "";
        if (access(rawName.c_str(), R_OK) == 0) return rawName;

        const char* baseDir = canvas() ? canvas_getdir(canvas())->s_name : ".";

        // 1. Check relative to patch canvas directory and upwards search for doc/sound or sound
        if (canvas()) {
            std::string cdir = canvas_getdir(canvas())->s_name;
            std::string candidate = cdir + "/" + rawName;
            if (access(candidate.c_str(), R_OK) == 0) return candidate;

            std::string up = cdir;
            for (int depth = 0; depth < 5; ++depth) {
                std::string c1 = up + "/doc/sound/" + rawName;
                if (access(c1.c_str(), R_OK) == 0) return c1;
                std::string c2 = up + "/sound/" + rawName;
                if (access(c2.c_str(), R_OK) == 0) return c2;
                std::string c3 = up + "/referencias/pure-data/doc/sound/" + rawName;
                if (access(c3.c_str(), R_OK) == 0) return c3;
                std::string c4 = up + "/referencias/pd-else/Documentation/Extra-files/audio/" + rawName;
                if (access(c4.c_str(), R_OK) == 0) return c4;
                up += "/..";
            }
        }

        // 2. Check Pd's sys_libdir
        if (sys_libdir && sys_libdir->s_name) {
            std::string lib = sys_libdir->s_name;
            std::string p1 = lib + "/doc/sound/" + rawName;
            if (access(p1.c_str(), R_OK) == 0) return p1;
            std::string p2 = lib + "/sound/" + rawName;
            if (access(p2.c_str(), R_OK) == 0) return p2;
            std::string p3 = lib + "/../doc/sound/" + rawName;
            if (access(p3.c_str(), R_OK) == 0) return p3;
        }

        // 3. Check Pd's search path via open_via_path
        char dirresult[MAXPDSTRING];
        char* nameresult = nullptr;
        int fd = open_via_path(baseDir, rawName.c_str(), "", dirresult, &nameresult, MAXPDSTRING, 1);
        if (fd >= 0) {
            sys_close(fd);
            return std::string(dirresult) + "/" + std::string(nameresult ? nameresult : rawName.c_str());
        }

        // Also check open_via_path with doc/sound/
        std::string sub = "doc/sound/" + rawName;
        fd = open_via_path(baseDir, sub.c_str(), "", dirresult, &nameresult, MAXPDSTRING, 1);
        if (fd >= 0) {
            sys_close(fd);
            return std::string(dirresult) + "/" + std::string(nameresult ? nameresult : sub.c_str());
        }

        // 4. macOS Pd app bundles fallback
#ifdef __APPLE__
        const char* macBundles[] = {
            "/Applications/Pd-0.56-2.app/Contents/Resources/doc/sound/",
            "/Applications/Pd-0.57-0.app/Contents/Resources/doc/sound/",
            "/Applications/Pd.app/Contents/Resources/doc/sound/",
            "/Applications/PlugData.app/Contents/Resources/doc/sound/"
        };
        for (const char* b : macBundles) {
            std::string cand = std::string(b) + rawName;
            if (access(cand.c_str(), R_OK) == 0) return cand;
        }
#endif

        return rawName;
    }

    // ------------------------------------------------------------------ Array naming
    // Arrays created by the object are local to the patch: "$0-<prefix>-<ch>" (real symbol "1234-buf-0").
    // The UI shows "$0-..." unless the name label is clicked (show_real_names).
    bool show_real_names = false;

    // read once, on Pd's thread: canvas_realizedollar() is not thread safe and the names are also
    // drawn by the render thread of each object
    std::string dollar_zero_;
    const std::string& dollarZero() const { return dollar_zero_; }

    std::string readDollarZero() {
        t_glist* cnv = this->canvas();
        if (!cnv) cnv = canvas_getcurrent();
        if (!cnv) return "0";
        t_symbol* z = canvas_realizedollar(cnv, gensym("$0"));
        return (z && z->s_name) ? z->s_name : "0";
    }

    // true when 'prefix' is already local ("$0-..." typed literally or already realized by Pd)
    bool prefixIsLocal() {
        if (global_name) return false;
        if (prefix.rfind("$0", 0) == 0) return true;
        const std::string dz = dollarZero() + "-";
        return prefix.rfind(dz, 0) == 0;
    }

    // real prefix: "1234-buf"
    std::string realPrefix() {
        if (global_name) return prefix;
        if (prefix.rfind("$0", 0) == 0) return dollarZero() + prefix.substr(2);
        if (prefixIsLocal()) return prefix;
        return dollarZero() + "-" + prefix;
    }

    // name shown in the UI: swaps the realized $0 for "$0" unless show_real_names
    std::string displayName(const std::string& real) {
        if (show_real_names) return real;
        const std::string dz = dollarZero() + "-";
        if (real.rfind(dz, 0) == 0) return "$0-" + real.substr(dz.size());
        return real;
    }

    std::string channelRealName(int c) {
        if (c < static_cast<int>(channel_names.size()) && !channel_names[static_cast<size_t>(c)].empty())
            return channel_names[static_cast<size_t>(c)];
        return realPrefix() + "-" + std::to_string(c);
    }

    // ------------------------------------------------------------------ Array helpers
    t_garray* findArray(t_symbol* sym) {
        if (!sym || !sym->s_name || !sym->s_name[0]) return nullptr;
        return reinterpret_cast<t_garray*>(pd_findbyclass(sym, garray_class));
    }

    t_garray* createArray(t_symbol* sym, int size) {
        if (!sym || !sym->s_name || !sym->s_name[0]) return nullptr;
        t_garray* ga = findArray(sym);
        if (ga) return ga;

        t_glist* cnv = this->canvas();
        if (!cnv) cnv = canvas_getcurrent();

        if (size <= 0) size = 48000;

        t_glist* gl = reinterpret_cast<t_glist*>(pd_new(canvas_class));
        if (!gl) return nullptr;
        glist_init(gl);
        gl->gl_owner = cnv;
        gl->gl_name = sym;
        gl->gl_x1 = 0;
        gl->gl_x2 = static_cast<t_float>(size > 1 ? size - 1 : 1);
        gl->gl_y1 = 1.0f;
        gl->gl_y2 = -1.0f;

        ga = graph_array(gl, sym, &s_float, static_cast<t_float>(size), 0);
        return ga;
    }

    void resolveArrays(bool allow_create = true) {
        arrays.resize(static_cast<size_t>(channels), nullptr);
        array_syms.assign(static_cast<size_t>(channels), nullptr);
        for (int c = 0; c < channels; ++c) {
            const std::string name = channelRealName(c);
            t_symbol* s = gensym(name.c_str());
            t_symbol* used = s;
            t_garray* ga = findArray(s);

            if (!ga && channels == 1) {
                // Check if mono alias without "-0" exists
                t_symbol* s_alias = gensym(realPrefix().c_str());
                ga = findArray(s_alias);
                if (ga) used = s_alias;
            }

            if (!ga && c >= static_cast<int>(channel_names.size()) && !prefixIsLocal()) {
                // legacy: a global array named "<prefix>-<ch>" that already exists is reused
                t_symbol* legacy = gensym((prefix + "-" + std::to_string(c)).c_str());
                ga = findArray(legacy);
                if (ga) used = legacy;
            }

            if (!ga && allow_create) {
                ga = createArray(s, buffer_size);
                if (channels == 1 && ga) {
                    t_symbol* s_alias = gensym(realPrefix().c_str());
                    if (!findArray(s_alias)) {
                        pd_bind(reinterpret_cast<t_pd*>(ga), s_alias);
                    }
                }
            }

            arrays[static_cast<size_t>(c)] = ga;
            array_syms[static_cast<size_t>(c)] = used;
            if (ga && c == 0) {
                int sz = 0;
                t_word* vec = nullptr;
                if (garray_getfloatwords(ga, &sz, &vec) && sz > 0) {
                    buffer_size = sz;
                }
            }
        }
    }

    // Publishes the arrays, size and name to the registry (Pd thread). Called when the contents change.
    void syncNode() {
        if (!ready) return;
        const std::string key = realPrefix();
        if (!node_ || node_->key != key) {
            if (node_) {
                node_->releaseWriter(this);
                gramsci::buffer::releaseNode(node_);
            }
            node_ = gramsci::buffer::publishNode(key);
        }
        node_->publish(array_syms, buffer_size, file_sr > 0.0f ? file_sr : sr);
    }

    float effectiveSrcSr() const {
        if (file_sr > 0.0f) return file_sr;
        if (node_) {
            const float nsr = node_->sr.load(std::memory_order_relaxed);
            if (nsr > 0.0f) return nsr;
        }
        return sr > 0.0f ? sr : 48000.0f;
    }

    static void onAsyncTick(GrBuf* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->drainAsyncJobs();
    }

    void applyChannelSamples(const std::vector<std::vector<float>>& chData, int newFrames, float newSr) {
        const int newChans = static_cast<int>(chData.size());
        if (newChans > 0 && newChans != channels) {
            channels = std::min(newChans, kMaxChannels);
            channel_names.clear();
            resolveArrays(true);
        }
        buffer_size = std::max(1, newFrames);
        file_sr = newSr > 0.0f ? newSr : 0.0f;

        for (int c = 0; c < channels && c < static_cast<int>(arrays.size()) && c < static_cast<int>(chData.size()); ++c) {
            t_garray* ga = arrays[static_cast<size_t>(c)];
            if (ga) {
                garray_resize_long(ga, buffer_size);
                int sz = 0;
                t_word* vec = nullptr;
                if (garray_getfloatwords(ga, &sz, &vec) && vec && sz >= buffer_size) {
                    const size_t copyN = std::min(static_cast<size_t>(buffer_size), chData[static_cast<size_t>(c)].size());
                    for (size_t i = 0; i < copyN; ++i) vec[i].w_float = chData[static_cast<size_t>(c)][i];
                    for (size_t i = copyN; i < static_cast<size_t>(buffer_size); ++i) vec[i].w_float = 0.0f;
                }
                garray_redraw(ga);
            }
        }
        if (node_) node_->publish(array_syms, buffer_size, effectiveSrcSr());
        waveChanged();
        checkChannels();
        repaint(gramsci::LAYER_ALL);
    }

    void drainAsyncJobs() {
        std::deque<AsyncJobResult> items;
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
            resample_busy_.store(false, std::memory_order_release);
            if (!r.ok || r.chData.empty() || r.chData[0].empty()) {
                pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: failed to %s '%s'",
                         r.is_load ? "load audio file" : "resample buffer", r.fname.c_str());
                continue;
            }
            const int newFrames = static_cast<int>(r.chData[0].size());
            applyChannelSamples(r.chData, newFrames, r.to_sr);
            if (r.is_load) {
                adm_scene = std::move(r.adm);
                opened_file = r.fname;
                has_selection = false;
                sel_start = 0.0f;
                sel_end = 1.0f;
                setPlayPosJump(0.0);
                cursor_on = false;
                resetLanes();
                setZoom(0.0, 1.0);
                const float dur_ms = r.to_sr > 0.0f ? (static_cast<float>(buffer_size) / r.to_sr) * 1000.0f : 0.0f;
                t_atom a[4];
                SETSYMBOL(&a[0], gensym(r.fname.c_str()));
                SETFLOAT(&a[1], static_cast<t_float>(channels));
                SETFLOAT(&a[2], static_cast<t_float>(buffer_size));
                SETFLOAT(&a[3], dur_ms);
                outletAnything(ctrlOutletIdx(), gensym("read"), 4, a);
                outletAnything(ctrlOutletIdx(), gensym("loaded"), 4, a);
            }
            if (r.from_sr > 0.0f && r.to_sr > 0.0f && std::fabs(r.from_sr - r.to_sr) >= 0.5f) {
                t_atom ra[2];
                SETFLOAT(&ra[0], r.from_sr);
                SETFLOAT(&ra[1], r.to_sr);
                outletAnything(ctrlOutletIdx(), gensym("resampled"), 2, ra);
            }
        }
    }

    // The threads never call Pd: this clock looks for their results. (They used to take sys_lock() to set it,
    // and deadlocked with the destructor, which waits for them with that lock held.)
    static constexpr double kAsyncPollMs = 10.0;
    void expectAsyncResult() {
        ++async_pending_;
        if (async_clock) clock_delay(async_clock, kAsyncPollMs);
    }

    void startAsyncLoadAndResample(const std::string& fname, const std::string& resolved, float target_sr) {
        resample_busy_.store(true, std::memory_order_release);
        expectAsyncResult();
        async_workers_.emplace_back([this, fname, resolved, target_sr]() {
            AsyncJobResult res;
            res.is_load = true;
            res.fname = fname;
            int fileChans = 0, fileFrames = 0;
            float fileSr = target_sr;
            std::vector<std::vector<float>> chData;
            bool ok = loadAudioFileMultichannel(resolved, fileChans, fileFrames, chData, fileSr, &res.adm);
            if (ok) {
                res.from_sr = fileSr > 0.0f ? fileSr : target_sr;
                res.to_sr = target_sr > 0.0f ? target_sr : res.from_sr;
                if (res.from_sr > 0.0f && res.to_sr > 0.0f && std::fabs(res.from_sr - res.to_sr) >= 0.5f) {
                    std::vector<std::vector<float>> rs;
                    ok = gramsci::resampleAudio(chData, res.from_sr, res.to_sr, rs);
                    if (ok) chData = std::move(rs);
                }
            }
            if (ok) {
                res.chData = std::move(chData);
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

    void startResampleJob(float target_sr) {
        const float cur_sr = effectiveSrcSr();
        if (!(cur_sr > 0.0f) || !(target_sr > 0.0f) || std::fabs(cur_sr - target_sr) < 0.5f) return;
        if (resample_busy_.exchange(true, std::memory_order_acq_rel)) return;
        std::vector<std::vector<float>> inData;
        for (int c = 0; c < channels; ++c) {
            const t_word* vec = nullptr;
            int n = 0;
            channelData(c, vec, n);
            if (!vec || n <= 0) continue;
            std::vector<float> ch(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) ch[static_cast<size_t>(i)] = vec[i].w_float;
            inData.push_back(std::move(ch));
        }
        if (inData.empty()) {
            resample_busy_.store(false, std::memory_order_release);
            return;
        }
        const std::string nm = realPrefix();
        expectAsyncResult();
        async_workers_.emplace_back([this, nm, inData = std::move(inData), cur_sr, target_sr]() mutable {
            AsyncJobResult res;
            res.is_load = false;
            res.fname = nm;
            res.from_sr = cur_sr;
            res.to_sr = target_sr;
            std::vector<std::vector<float>> outData;
            if (gramsci::resampleAudio(inData, cur_sr, target_sr, outData)) {
                res.chData = std::move(outData);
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

    // ------------------------------------------------------------------ Open audio file
    bool openFile(const std::string& fname) {
        if (fname.empty()) return false;
        std::string resolved = resolveAudioPath(fname);
        if (resample_mode != ResampleOff && async_clock) {
            startAsyncLoadAndResample(fname, resolved, sr > 0.0f ? sr : 48000.0f);
            return true;
        }
        int fileChans = 0, fileFrames = 0;
        float fileSr = 48000.0f;
        std::vector<std::vector<float>> chData;

        if (!loadAudioFileMultichannel(resolved, fileChans, fileFrames, chData, fileSr, &adm_scene)) {
            pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: failed to load audio file '%s'", fname.c_str());
            return false;
        }

        // Adjust channel count if file has more channels
        if (fileChans > 0 && fileChans != channels) {
            channels = fileChans;
            channel_names.clear();
            resolveArrays(true);
        }
        buffer_size = fileFrames;
        file_sr = fileSr > 0.0f ? fileSr : 0.0f;

        // Resize all channel arrays and fill with decoded samples
        for (int c = 0; c < channels && c < static_cast<int>(arrays.size()) && c < static_cast<int>(chData.size()); ++c) {
            t_garray* ga = arrays[static_cast<size_t>(c)];
            if (ga) {
                garray_resize_long(ga, buffer_size);
                int sz = 0;
                t_word* vec = nullptr;
                if (garray_getfloatwords(ga, &sz, &vec) && vec && sz >= buffer_size) {
                    for (int i = 0; i < buffer_size; ++i) {
                        vec[i].w_float = chData[static_cast<size_t>(c)][static_cast<size_t>(i)];
                    }
                }
                garray_redraw(ga);
            }
        }

        waveChanged();
        opened_file = fname;
        has_selection = false;
        sel_start = 0.0f;
        sel_end = 1.0f;
        setPlayPosJump(0.0);
        cursor_on = false;
        resetLanes();
        setZoom(0.0, 1.0);
        checkChannels();
        repaint(gramsci::LAYER_ALL);

        // Emit notification on control outlet
        const float dur_ms = sr > 0.0f ? (static_cast<float>(buffer_size) / sr) * 1000.0f : 0.0f;
        t_atom a[4];
        SETSYMBOL(&a[0], gensym(fname.c_str()));
        SETFLOAT(&a[1], static_cast<t_float>(channels));
        SETFLOAT(&a[2], static_cast<t_float>(buffer_size));
        SETFLOAT(&a[3], dur_ms);
        outletAnything(ctrlOutletIdx(), gensym("read"), 4, a);
        return true;
    }

    void onFileDrop(const std::vector<std::string>& paths) { openFile(paths.front()); }

    void emitSelection() {
        t_atom a[4];
        SETFLOAT(&a[0], sel_start);
        SETFLOAT(&a[1], sel_end);
        const float dur_ms = sr > 0.0f ? (static_cast<float>(buffer_size) / sr) * 1000.0f : 0.0f;
        SETFLOAT(&a[2], sel_start * dur_ms);
        SETFLOAT(&a[3], sel_end * dur_ms);
        outletAnything(ctrlOutletIdx(), gensym("selection"), 4, a);
    }

    static int framesFor(double seconds, double rate) {
        const double n = std::isfinite(seconds) ? seconds * rate : 0.0;
        return static_cast<int>(std::clamp(std::round(n), 1.0, 1073741824.0));
    }

    // resizes every channel (Pd thread) and reports the new length
    void resizeFrames(long n) {
        if (n <= 0) return;
        buffer_size = static_cast<int>(n);
        file_sr = 0.0f;
        for (auto* ga : arrays) {
            if (ga) {
                garray_resize_long(ga, n);
                garray_redraw(ga);
            }
        }
        waveChanged();
        repaint(gramsci::LAYER_MAIN);
        t_atom a;
        SETFLOAT(&a, static_cast<t_float>(buffer_size));
        outletAnything(ctrlOutletIdx(), gensym("size"), 1, &a);
    }

    // ------------------------------------------------------------------ Setup
    void setup(const gramsci::ArgParser& p) {
        dollar_zero_ = readDollarZero();
        prefix = p.getString("prefix name", p.getPositionalString(0, "buf"));
        global_name = p.getBool("global", false);
        write_folder = p.getString("folder", "");
        write_overwrite = p.getBool("overwrite", false);
        write_fmt = gramsci::wavwrite::parseFormat(p.getString("bits", "").empty() ? std::to_string(static_cast<int>(p.getFloat("bits", 24.0f))) : p.getString("bits", ""));
        channels = std::clamp(static_cast<int>(p.getFloat("channels ch", p.getPositionalFloat(1, 1.0f))), 1, kMaxChannels);
        buffer_size = std::max(1, static_cast<int>(p.getFloat("size samples len buffer", p.getPositionalFloat(2, 48000.0f))));
        // the length may also be given as a time, at the sample rate of Pd: @sizems <ms> or @sizes <s>
        {
            const double rate = std::max(1.0f, sys_getsr());
            if (p.has("sizems")) buffer_size = framesFor(0.001 * p.getFloat("sizems", 1000.0f), rate);
            else if (p.has("sizes")) buffer_size = framesFor(p.getFloat("sizes", 1.0f), rate);
        }
        expanded = p.getBool("expanded expand view", false);
        fontsize = p.getFloat("fontsize fs", 9.0f);

        enable_rec = p.getBool("enablerec rec", false);
        enable_play = p.getBool("enableplay play", false);
        loop_rec.store(p.getBool("looprec", false));
        play_loop.store(p.getBool("loop", false));
        play_speed.store(p.getFloat("speed", 1.0f));

        if (p.hasFlag("poly")) {
            poly_mode = p.getBool("poly", true);
        } else if (p.has("mode")) {
            const std::string ms = p.getString("mode");
            poly_mode = (ms == "poly") || (ms.empty() && p.getFloat("mode", 0.0f) != 0.0f);
        }
        default_easing = p.getText("easing curve reasing", "linear");
        if (default_easing.empty() || default_easing == "line") default_easing = "linear";
        default_env_text = p.getText("env envelope", "gate");
        if (default_env_text.empty()) default_env_text = "gate";
        refreshDefaultEnv();

        fps = std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f);
        setGuiFps(fps);
        sr = std::max(1.0f, sys_getsr());
        sr_comp.store(p.getBool("srcomp", true));
        {
            const std::string rm = p.getString("resample", "off");
            resample_mode = (rm == "load") ? ResampleLoad : (rm == "auto") ? ResampleAuto : ResampleOff;
        }
        if (p.has("sr")) file_sr = std::max(0.0f, p.getFloat("sr", 0.0f));
        async_clock = clock_new(this, reinterpret_cast<t_method>(&GrBuf::onAsyncTick));

        float w = p.getFloat("width w", 240.0f);
        float h = p.getFloat("height h", 80.0f);
        if (h >= 40.0f) expanded_height = h;

        dark_theme = p.getBool("dark", true) && !p.getBool("light", false);
        applyTheme(dark_theme);
        useTheme(p);
        // explicit colors win over the theme
        c_bg = colorArg(p, "bgcolor bg", c_bg);
        c_wave = colorArg(p, "wavecolor color", c_wave);
        c_text = colorArg(p, "textcolor text", c_text);
        if (p.has("textcolor text")) c_bar_ink.reset();
        c_head = colorArg(p, "headcolor", c_head);
        if (p.has("headcolor")) c_play_cursor.reset();
        c_rechead = colorArg(p, "recheadcolor", c_rechead);
        if (p.has("recheadcolor")) c_rec_cursor.reset();
        transport = p.getBool("transport", false);
        zoombar = p.getBool("zoombar", true);
        ext_heads = p.getBool("extheads extplayheads", false);
        if (transport) expanded_height = std::max(expanded_height, transportMinHeight());

        for (int k = 0; k < kNumBuses; ++k) bus_name[k] = p.getString(busClass(k), "");
        if (poly_mode && !p.has("enableplay play") && bus_name[BusSend].empty() && bus_name[BusThrow].empty()) {
            enable_play = true;
        }

        resolveArrays(true);

        // I/O setup:
        // Inlet 0 accepts snake~ multichannel input (if enable_rec) + control messages
        hdr.siginlets = 1;
        hdr.inlets = 1;

        if (enable_play) {
            createDspOutlets(1, 1);
        } else {
            createOutlets(1);
        }

        if (this->hasGui()) {
            setResizable(true, 100, static_cast<int>(compact_height), false);
            if (expanded) {
                setSize(w, expanded_height);
            } else {
                setSize(w, compact_height);
            }
        }

        anim_clock = clock_new(this, reinterpret_cast<t_method>(&GrBuf::onAnimTick));

        bindExtra("#keyname", KEYNAME);
        bindExtra("luakeys", LUAKEYS);

        // a file dropped on the object loads like `open`
#ifdef __APPLE__
        acceptFileDrops({"wav", "wave", "bwf", "aif", "aiff", "aifc", "caf", "au", "snd", "mp3", "mp2", "m4a", "aac", "flac"});
#else
        acceptFileDrops({"wav", "wave"});
#endif

        // Preload file if passed via @file
        if (p.has("file")) {
            openFile(p.getString("file", ""));
        }

        createBuses();
        ready = true;
        syncNode();
        startWatch();
    }

    // ------------------------------------------------------------------ Watch (other objects on the same buffer)
    t_clock* watch_clock = nullptr;

    void startWatch() {
        watch_clock = clock_new(this, reinterpret_cast<t_method>(&GrBuf::onWatchTick));
        clock_delay(watch_clock, 100.0);
    }

    // another gr.rec~ writing, or gr.play~ reading, this buffer
    bool extActive() const {
        if (!node_) return false;
        const void* w = node_->writer.load(std::memory_order_relaxed);
        if (w && w != this) return true;
        return ext_heads && node_->activeReaders() > 0;
    }

    // Pd thread (with the state lock): takes in the frames another recorder wrote, so that only those
    // blocks of the waveform are read again
    void takeExternalWrites() {
        if (!node_) return;
        const void* w = node_->writer.load(std::memory_order_relaxed);
        const uint64_t wc = node_->write_count.load(std::memory_order_acquire);
        if (w == this) { ext_seen_ = wc; return; }
        if (wc != ext_seen_) {
            const uint64_t fresh = wc - ext_seen_;
            ext_seen_ = wc;
            rec_pos.store(node_->write_pos.load(std::memory_order_acquire), std::memory_order_release);
            rec_count_.fetch_add(fresh, std::memory_order_acq_rel);
        }
    }

    static void onWatchTick(GrBuf* self) {
        {
            gramsci::StateLock lk(self->stateMutex());
            for (const auto& r : self->write_jobs_.poll()) self->emitWritten(r);
            if (self->extActive()) self->startAnimClock();
            else if (self->node_) self->takeExternalWrites();
        }
        clock_delay(self->watch_clock, 100.0);
    }

    void emitWritten(const gramsci::wavwrite::WriteResult& r) {
        if (!r.ok) {
            t_atom a;
            SETSYMBOL(&a, gensym(r.path.c_str()));
            outletAnything(ctrlOutletIdx(), gensym("writeerror"), 1, &a);
            return;
        }
        t_atom a[4];
        SETSYMBOL(&a[0], gensym(r.path.c_str()));
        SETFLOAT(&a[1], static_cast<t_float>(r.channels));
        SETFLOAT(&a[2], static_cast<t_float>(r.frames));
        SETFLOAT(&a[3], static_cast<t_float>(r.ms));
        outletAnything(ctrlOutletIdx(), gensym("write"), 4, a);
    }

    // write <file> [<a> <b>]: the whole buffer or a normalized part, on a thread of its own
    void writeFile(int argc, t_atom* argv) {
        if (argc < 1 || argv[0].a_type != A_SYMBOL) {
            pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: write needs a file name");
            return;
        }
        double a = 0.0, e = 1.0;
        if (argc >= 3 && argv[1].a_type == A_FLOAT && argv[2].a_type == A_FLOAT) {
            a = std::clamp(static_cast<double>(atom_getfloat(&argv[1])), 0.0, 1.0);
            e = std::clamp(static_cast<double>(atom_getfloat(&argv[2])), 0.0, 1.0);
            if (e < a) std::swap(a, e);
        } else if (argc == 1 && has_selection) {
            a = sel_start;
            e = sel_end;
        }
        std::vector<std::vector<float>> data;
        for (int c = 0; c < channels; ++c) {
            const t_word* vec;
            int n;
            channelData(c, vec, n);
            if (!vec) continue;
            const int i0 = static_cast<int>(a * n), i1 = std::max(i0 + 1, std::min(n, static_cast<int>(e * n)));
            std::vector<float> v(static_cast<size_t>(std::max(0, i1 - i0)));
            for (size_t i = 0; i < v.size(); ++i) v[i] = vec[static_cast<size_t>(i0) + i].w_float;
            data.push_back(std::move(v));
        }
        if (data.empty() || data[0].empty()) return;
        t_glist* cnv = canvas() ? canvas() : canvas_getcurrent();
        const std::string base = cnv ? canvas_getdir(cnv)->s_name : ".";
        const std::string path = gramsci::wavwrite::uniquePath(
            gramsci::wavwrite::joinPath(base, write_folder, argv[0].a_w.w_symbol->s_name), write_overwrite);
        write_jobs_.start(path, std::move(data), effectiveSrcSr(), write_fmt,
                          adm_scene.empty() ? nullptr : &adm_scene);
    }

    // ------------------------------------------------------------------ Animation Clock
    void startAnimClock() {
        if (!anim_clock_running.exchange(true)) {
            double delay_ms = 1000.0 / static_cast<double>(fps > 0.0f ? fps : 30.0f);
            clock_delay(anim_clock, delay_ms);
        }
    }

    static void onAnimTick(GrBuf* self) {
        gramsci::StateLock lk(self->stateMutex());

        // Emit notifications on main thread
        if (self->notify_play_done.exchange(false)) {
            t_atom a;
            SETSYMBOL(&a, gensym("done"));
            self->outletAnything(self->ctrlOutletIdx(), gensym("play"), 1, &a);
        }
        gramsci::poly::DoneEvent doneEv{};
        while (self->poly_pool.popDone(doneEv)) {
            t_atom a;
            doneEv.id.toAtom(a);
            self->outletAnything(self->ctrlOutletIdx(), gensym("done"), 1, &a);
        }
        if (self->notify_rec_done.exchange(false)) {
            if (self->node_) self->node_->releaseWriter(self);
            for (auto* ga : self->arrays) {
                if (ga) garray_redraw(ga);
            }
            t_atom a;
            SETSYMBOL(&a, gensym("done"));
            self->outletAnything(self->ctrlOutletIdx(), gensym("record"), 1, &a);
        }

        self->takeExternalWrites();
        const bool is_rec = self->recording.load(std::memory_order_relaxed);
        const bool is_play = self->playing.load(std::memory_order_relaxed);
        const bool is_poly = self->poly_pool.anyActive();

        if (is_rec || is_play || is_poly || self->scrub_active.load(std::memory_order_relaxed) || self->extActive()) {
            if (is_rec || is_play) self->followPlayhead();
            self->repaint(gramsci::LAYER_MAIN);
            double delay_ms = 1000.0 / static_cast<double>(self->fps > 0.0f ? self->fps : 30.0f);
            clock_delay(self->anim_clock, delay_ms);
        } else {
            // Both finished or stopped: perform final repaint and STOP timer!
            for (auto* ga : self->arrays) {
                if (ga) garray_redraw(ga);
            }
            self->repaint(gramsci::LAYER_MAIN);
            self->anim_clock_running.store(false, std::memory_order_release);
        }
    }

    // ------------------------------------------------------------------ DSP
    static void callDsp(t_pd* obj, t_signal** sp) {
        t_gotfn fn = zgetfn(obj, gensym("dsp"));
        if (fn) reinterpret_cast<void (*)(void*, t_signal**)>(reinterpret_cast<void*>(fn))(obj, sp);
    }

    // receive~ / catch~: their dsp method replaces the signal pointer with a new output signal
    Source addSource(t_pd* obj, const t_signal& like) {
        if (!obj) return {};
        t_signal tmp = like;
        t_signal* sig = &tmp;
        callDsp(obj, &sig);
        if (sig == &tmp) return {};
        return {sig->s_vec, sig->s_nchans};
    }

    // send~ / throw~: their dsp method reads the playback buffer
    void addSink(t_pd* obj, const t_signal& like) {
        if (!obj) return;
        t_signal tmp = like;
        tmp.s_vec = play_.data();
        tmp.s_nchans = dsp_ch;
        t_signal* sig = &tmp;
        callDsp(obj, &sig);
    }

    void dspSetup(t_signal** sp) {
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0f;
        if (node_ && file_sr <= 0.0f && node_->sr.load(std::memory_order_relaxed) <= 0.0f) {
            node_->sr.store(sr, std::memory_order_relaxed);
        }
        if (resample_mode == ResampleAuto && buffer_size > 1 && std::fabs(effectiveSrcSr() - sr) >= 0.5f) {
            startResampleJob(sr);
        }
        const t_signal inlet = *sp[0];   // copy: Pd may recycle this signal for the ones created below
        const int n = inlet.s_n;

        dsp_ch = std::max(1, channels);
        mix_.assign(static_cast<size_t>(dsp_ch * n), 0.0f);
        play_.assign(static_cast<size_t>(dsp_ch * n), 0.0f);
        src_inlet = enable_rec ? Source{inlet.s_vec, inlet.s_nchans} : Source{};
        src_receive = src_catch = Source{};
        out_vec_ = nullptr;
        dsp_play_pos_ = play_pos.load(std::memory_order_relaxed);
        scrub_s1_ = dsp_play_pos_;
        xfade_ = 0.0;

        if (enable_play) {
            signal_setmultiout(&sp[1], dsp_ch);
            out_vec_ = sp[1]->s_vec;
        }

        if (!canRecord() && !canPlay()) return;

        // The inlet vector may be reused by the signals below, so it is read first
        dsp_add(&GrBuf::inletCallback, 2, this, static_cast<t_int>(n));
        src_receive = addSource(bus_obj[BusReceive], inlet);
        src_catch = addSource(bus_obj[BusCatch], inlet);
        dsp_add(&GrBuf::performCallback, 2, this, static_cast<t_int>(n));
        addSink(bus_obj[BusSend], inlet);
        addSink(bus_obj[BusThrow], inlet);
    }

    static t_int* inletCallback(t_int* w) {
        auto* self = reinterpret_cast<GrBuf*>(w[1]);
        const int n = static_cast<int>(w[2]);
        std::fill(self->mix_.begin(), self->mix_.end(), 0.0f);
        self->mixIn(self->src_inlet, n);
        return w + 3;
    }

    // Sums a source into the recording mix, channel by channel
    void mixIn(const Source& s, int n) {
        if (!s.vec) return;
        const int count = std::min(dsp_ch, s.nch) * n;
        for (int i = 0; i < count; ++i) mix_[static_cast<size_t>(i)] += s.vec[i];
    }

    static t_int* performCallback(t_int* w) {
        auto* self = reinterpret_cast<GrBuf*>(w[1]);
        int n = static_cast<int>(w[2]);
        self->perform(n);
        return w + 3;
    }

    void perform(int n) {
        // --- 1. Multichannel Recording (inlet + receive~ + catch~) ---
        mixIn(src_receive, n);
        mixIn(src_catch, n);
        const int in_chans = std::max({src_inlet.nch, src_receive.nch, src_catch.nch});
        if (in_chans > 0 && recording.load(std::memory_order_relaxed)) {
            uint32_t pos = rec_pos.load(std::memory_order_relaxed);
            const int active_ch = std::min(dsp_ch, in_chans);

            for (int c = 0; c < active_ch && c < static_cast<int>(arrays.size()); ++c) {
                t_garray* ga = arrays[static_cast<size_t>(c)];
                if (!ga) continue;
                int sz = 0;
                t_word* vec = nullptr;
                if (garray_getfloatwords(ga, &sz, &vec) && vec && sz > 0) {
                    const t_sample* ch_in = mix_.data() + c * n;
                    for (int i = 0; i < n; ++i) {
                        uint32_t dst = pos + static_cast<uint32_t>(i);
                        if (loop_rec.load(std::memory_order_relaxed) && buffer_size > 0) dst %= static_cast<uint32_t>(buffer_size);
                        if (dst < static_cast<uint32_t>(sz)) {
                            vec[dst].w_float = ch_in[i];
                        }
                    }
                }
            }

            // how much of the buffer got new audio: the picture reads only that again
            const bool circular = loop_rec.load(std::memory_order_relaxed);
            const uint32_t room = pos < static_cast<uint32_t>(buffer_size) ? static_cast<uint32_t>(buffer_size) - pos : 0;
            rec_count_.fetch_add(circular ? static_cast<uint32_t>(n) : std::min(static_cast<uint32_t>(n), room),
                                 std::memory_order_acq_rel);

            pos += static_cast<uint32_t>(n);
            if (loop_rec.load(std::memory_order_relaxed)) {
                const uint32_t bs = static_cast<uint32_t>(buffer_size);
                if (pos >= bs) {
                    pos %= bs;
                    rec_wrapped.store(true, std::memory_order_relaxed);
                }
                rec_pos.store(pos, std::memory_order_release);
            } else if (pos >= static_cast<uint32_t>(buffer_size)) {
                recording.store(false, std::memory_order_release);
                rec_pos.store(static_cast<uint32_t>(buffer_size), std::memory_order_release);
                dirty.store(true, std::memory_order_release);
                notify_rec_done.store(true, std::memory_order_release);
            } else {
                rec_pos.store(pos, std::memory_order_release);
            }
        }

        // --- 2. Multichannel Playback (mono transport + polyphonic voice pool) ---
        if (canPlay()) {
            t_sample* out_vec = play_.data();
            std::fill(play_.begin(), play_.end(), 0.0f);

            t_word* ch_vec[kMaxChannels] = {};
            int ch_sz[kMaxChannels] = {};
            const int n_arr = std::min({dsp_ch, kMaxChannels, static_cast<int>(arrays.size())});
            for (int c = 0; c < n_arr; ++c) {
                if (arrays[static_cast<size_t>(c)]) {
                    int sz = 0;
                    t_word* vec = nullptr;
                    if (garray_getfloatwords(arrays[static_cast<size_t>(c)], &sz, &vec) && vec && sz > 0) {
                        ch_vec[c] = vec;
                        ch_sz[c] = sz;
                    }
                }
            }

            const bool is_play = playing.load(std::memory_order_relaxed);
            const bool is_pause = paused.load(std::memory_order_relaxed);
            const bool scrub = scrub_active.load(std::memory_order_acquire);

            if (buffer_size > 0 && (is_play || scrub || play_env_ > 0.0)) {
                const float spd = play_speed.load(std::memory_order_relaxed);
                const bool loop = play_loop.load(std::memory_order_relaxed);
                const double s_start = has_selection ? (static_cast<double>(sel_start) * static_cast<double>(buffer_size)) : 0.0;
                double s_end = has_selection ? (static_cast<double>(sel_end) * static_cast<double>(buffer_size)) : static_cast<double>(buffer_size);
                if (s_end <= s_start) s_end = s_start + 1.0;
                const int is0 = static_cast<int>(s_start);
                const int is1 = static_cast<int>(s_end);
                const double fade_step = 1000.0 / (5.0 * static_cast<double>(std::max(1.0f, sr)));
                const double scrub_alpha = 1.0 - std::exp(-1.0 / (0.012 * static_cast<double>(std::max(1.0f, sr))));
                const double env_alpha = 1.0 - std::exp(-1.0 / (0.008 * static_cast<double>(std::max(1.0f, sr))));

                if (play_seek_pending.exchange(false, std::memory_order_acq_rel)) {
                    const double target = std::clamp(play_seek_to.load(std::memory_order_relaxed), 0.0, static_cast<double>(std::max(0, buffer_size - 1)));
                    if (!scrub && play_env_ > 1e-4 && std::fabs(target - dsp_play_pos_) > 1.0) {
                        xfade_p_ = dsp_play_pos_;
                        xfade_ = 1.0;
                        xfade_step_ = fade_step;
                    } else {
                        xfade_ = 0.0;
                    }
                    dsp_play_pos_ = target;
                    scrub_s1_ = target;
                }
                if (scrub && !was_scrub_) {
                    scrub_s1_ = dsp_play_pos_;
                    xfade_ = 0.0;
                    scrub_env_ = play_env_;
                } else if (!scrub && was_scrub_) {
                    play_env_ = scrub_env_;
                }
                was_scrub_ = scrub;

                const double scrub_lo = (is_play && has_selection) ? s_start : 0.0;
                const double scrub_hi = (is_play && has_selection) ? std::max(s_start, s_end - 1.0) : static_cast<double>(std::max(0, buffer_size - 1));

                for (int i = 0; i < n; ++i) {
                    if (scrub) {
                        const double target = std::clamp(scrub_target.load(std::memory_order_relaxed), scrub_lo, scrub_hi);
                        scrub_s1_ += scrub_alpha * (target - scrub_s1_);
                        const double prev = dsp_play_pos_;
                        dsp_play_pos_ = std::clamp(dsp_play_pos_ + scrub_alpha * (scrub_s1_ - dsp_play_pos_), scrub_lo, scrub_hi);
                        const double vel = std::fabs(dsp_play_pos_ - prev);
                        const double want_env = std::clamp(vel / 0.015, 0.0, 1.0);
                        scrub_env_ += env_alpha * (want_env - scrub_env_);
                        const float g = static_cast<float>(scrub_env_);
                        if (g > 1e-6f) {
                            for (int c = 0; c < n_arr; ++c) {
                                const t_word* vec = ch_vec[c];
                                const int sz = ch_sz[c];
                                if (!vec || sz <= 0) continue;
                                out_vec[c * n + i] += gramsci::buffer::cubicRead(vec, sz, dsp_play_pos_, false, 0, sz) * g;
                            }
                        }
                        continue;
                    }

                    const bool want = is_play && !is_pause;
                    if (!want && play_env_ <= 0.0) break;
                    if (dsp_play_pos_ < s_start || dsp_play_pos_ >= s_end) {
                        if (loop && (s_end > s_start)) {
                            if (dsp_play_pos_ >= s_end) {
                                dsp_play_pos_ = s_start + std::fmod(dsp_play_pos_ - s_start, s_end - s_start);
                            } else {
                                while (dsp_play_pos_ < s_start) dsp_play_pos_ += (s_end - s_start);
                            }
                        } else {
                            playing.store(false, std::memory_order_release);
                            notify_play_done.store(true, std::memory_order_release);
                            play_env_ = 0.0;
                            xfade_ = 0.0;
                            break;
                        }
                    }

                    play_env_ = want ? std::min(1.0, play_env_ + fade_step) : std::max(0.0, play_env_ - fade_step);
                    const float g = static_cast<float>(play_env_);
                    const float xf = static_cast<float>(xfade_);
                    for (int c = 0; c < n_arr; ++c) {
                        const t_word* vec = ch_vec[c];
                        const int sz = ch_sz[c];
                        if (!vec || sz <= 0) continue;
                        float s = gramsci::buffer::cubicRead(vec, sz, dsp_play_pos_, loop, is0, is1);
                        if (xf > 0.0f) {
                            const float fold = gramsci::buffer::cubicRead(vec, sz, xfade_p_, loop, is0, is1);
                            s = s * (1.0f - xf) + fold * xf;
                        }
                        out_vec[c * n + i] += s * g;
                    }

                    const float src_r = effectiveSrcSr();
                    const double sr_scale = (sr_comp.load(std::memory_order_relaxed) && sr > 0.0f && src_r > 0.0f)
                        ? (static_cast<double>(src_r) / static_cast<double>(sr)) : 1.0;
                    const double eff_spd = static_cast<double>(spd) * sr_scale;
                    dsp_play_pos_ += eff_spd;
                    if (xfade_ > 0.0) {
                        xfade_p_ += eff_spd;
                        xfade_ = std::max(0.0, xfade_ - xfade_step_);
                    }
                }
                play_pos.store(dsp_play_pos_, std::memory_order_release);
            } else if (play_seek_pending.exchange(false, std::memory_order_acq_rel)) {
                dsp_play_pos_ = std::clamp(play_seek_to.load(std::memory_order_relaxed), 0.0, static_cast<double>(std::max(0, buffer_size - 1)));
                scrub_s1_ = dsp_play_pos_;
                play_pos.store(dsp_play_pos_, std::memory_order_release);
            }

            // Polyphonic voice pool (up to 64 voices with independent slice, rate and envelope)
            if ((poly_mode || poly_pool.anyActive()) && buffer_size > 1) {
                const double totalFrames = static_cast<double>(buffer_size);
                for (auto& v : poly_pool.voices) {
                    if (!v.active.load(std::memory_order_acquire)) continue;
                    if (v.paused && !v.releasing) continue;

                    const double sStart = static_cast<double>(v.norm_start) * totalFrames;
                    const double sEnd = std::max(sStart + 1.0, static_cast<double>(v.norm_end) * totalFrames);
                    const double rangeLen = std::max(1.0, sEnd - sStart);
                    const int iS0 = std::clamp(static_cast<int>(sStart), 0, buffer_size - 1);
                    const int iS1 = std::clamp(static_cast<int>(std::ceil(sEnd)), iS0 + 1, buffer_size);
                    const float poly_src_r = effectiveSrcSr();
                    const double poly_sr_scale = (sr_comp.load(std::memory_order_relaxed) && sr > 0.0f && poly_src_r > 0.0f)
                        ? (static_cast<double>(poly_src_r) / static_cast<double>(sr)) : 1.0;
                    const double step = static_cast<double>(v.rate) * poly_sr_scale;
                    const double absStep = std::fabs(step);
                    double pos = v.pos;

                    for (int i = 0; i < n; ++i) {
                        if (!v.releasing) {
                            if (step >= 0.0 && pos >= sEnd) {
                                if (v.loop) {
                                    pos = sStart + std::fmod(pos - sStart, rangeLen);
                                } else {
                                    v.active.store(false, std::memory_order_release);
                                    poly_pool.pushDone(v.id, 0);
                                    break;
                                }
                            } else if (step < 0.0 && pos < sStart) {
                                if (v.loop) {
                                    pos = sEnd - std::fmod(sEnd - pos, rangeLen);
                                } else {
                                    v.active.store(false, std::memory_order_release);
                                    poly_pool.pushDone(v.id, 0);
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
                                                               std::max(0.0, distEnd), absStep, sr, v.loop) * v.gain;
                        if (v.releasing) {
                            envGain *= static_cast<float>(v.rel_left) / static_cast<float>(std::max(1, v.rel_total));
                            if (--v.rel_left <= 0) {
                                v.active.store(false, std::memory_order_release);
                                break;
                            }
                        }

                        for (int c = 0; c < n_arr; ++c) {
                            if (!ch_vec[c]) continue;
                            const float smp = gramsci::poly::sampleWordBuf(
                                ch_vec[c], ch_sz[c], pos, iS0, std::min(iS1, ch_sz[c]), v.loop);
                            out_vec[c * n + i] += smp * envGain;
                        }

                        if (!v.paused) pos += step;
                    }

                    v.pos = pos;
                    v.vis_norm.store(static_cast<float>(std::clamp(pos / totalFrames, 0.0, 1.0)), std::memory_order_relaxed);
                }
            }

            if (out_vec_) std::copy(play_.begin(), play_.end(), out_vec_);
        }
    }

    // ------------------------------------------------------------------ Mouse & Resize
    bool isShiftDown(int mods) const {
        if (shift_down) return true;
        if (mods & 1) return true;
#ifdef __APPLE__
        CGEventFlags cgFlags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
        if (cgFlags & kCGEventFlagMaskShift) return true;
#endif
        return false;
    }

    // Cmd on macOS, Ctrl elsewhere
    bool isSelectDown(int mods) const {
#ifdef __APPLE__
        (void)mods;
        return (CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState) & kCGEventFlagMaskCommand) != 0;
#else
        return ctrl_down || (mods & 2);   // Pd reports Ctrl in run mode in the same bit as Alt
#endif
    }

    void sizeTo(float w, float h) {
        expected_w = static_cast<int>(std::round(w));
        expected_h = static_cast<int>(std::round(h));
        setSize(w, h);
    }

    void mousePressed(float x, float y, int, int mods) {
        const float W = static_cast<float>(width());
        const float rulerH = 17.0f;

        // Compact view with transport: the buttons act without expanding the object
        if (!expanded && transport) {
            for (const auto& b : compactButtons()) {
                if (x >= b.x - 3.0f && x <= b.x + b.s + 3.0f) {
                    if (b.enabled) pressButton(b.id);
                    return;
                }
            }
        }

        // Header icons: all channels / channel pages, and selection view
        if (expanded && y <= rulerH) {
            for (const auto& ic : headerIcons()) {
                if (x >= ic.x - 2.5f && x < ic.x + kHdrIcon + 2.5f) {
                    pressHeaderIcon(ic.id);
                    return;
                }
            }
        }

        // Click on the array name: toggles "$0-name" <-> real name ("1234-name")
        {
            const std::string t = expanded ? expandedTitle() : compactTitle();
            const float tx = expanded ? 10.0f : compactTitleX();
            const float tw = textWidth(t, expanded ? 8.5f : 9.5f);
            const float th = expanded ? rulerH : compact_height;
            if (x >= tx - 2.0f && x <= tx + tw + 4.0f && y <= th) {
                show_real_names = !show_real_names;
                repaint(gramsci::LAYER_ALL);
                return;
            }
        }

        if (!expanded) {
            // Expand ONLY when clicking on the bar (near the chevron at right or on bar)
            if (x >= W - 35.0f || y <= compact_height) {
                expanded = true;
                sizeTo(W, expanded_height);
                repaint(gramsci::LAYER_ALL);
            }
            return;
        }

        // Expanded mode:
        // 1. Collapse ONLY if clicking on the header bar near the chevron
        if (y <= rulerH && x >= W - 28.0f) {
            expanded = false;
            sizeTo(W, compact_height);
            repaint(gramsci::LAYER_ALL);
            return;
        }

        // 2. Transport bar (optional): buttons and global position track
        const Lay L = lay();
        if (transport && y >= L.tbY) {
            for (const auto& b : buttons(L)) {
                if (b.enabled && x >= b.x - 3.0f && x <= b.x + b.s + 3.0f && y >= b.y - 2.0f && y <= b.y + b.s + 2.0f) {
                    pressButton(b.id);
                    return;
                }
            }
            if (y < L.posY) {                        // zoom scrollbar
                pressZoomBar(L, x, y);
            } else if (y < L.posY + 15.0f) {         // track row: click/drag seeks
                drag_mode = DragMode::SeekTrack;
                seekToNorm((x - L.wx) / L.ww, false);
            }
            return;
        }

        // 3. Waveform Interaction
        //    plain click / drag: moves the playback ruler; plain double click: removes it
        //    Cmd (macOS) or Ctrl + drag: selects; Cmd/Ctrl + double click: clears the selection
        const float wy = L.wy;

        if (y >= wy && y < wy + L.wh + 3.0f) {
            // channel scrollbar, at the right of the waveform
            if (laneBar() && x >= L.wx + L.ww + 1.0f) {
                pressLaneBar(L, x, y);
                return;
            }
            // channel strip (left) and channel names: mark channels
            int c = (channels > 1 && x < L.wx - 1.0f) ? laneAt(L, y) : -1;
            const bool strip = c >= 0;
            if (c < 0) c = nameAt(L, x, y);
            if (c >= 0) {
                last_click_time = {};
                drag_marks = isSelectDown(mods) ? marks : std::set<int>{};
                clickName(c, isSelectDown(mods), isShiftDown(mods));
                drag_mode = strip ? DragMode::MarkRange : DragMode::None;
                return;
            }

            const float normX = xToNorm(L, x);
            const bool select = isSelectDown(mods);
            drag_anchor_x = normX;
            drag_press_px = x;
            drag_init_start = sel_start;
            drag_init_end = sel_end;
            drag_moved = false;
            drag_mode = DragMode::None;

            const auto now = std::chrono::steady_clock::now();
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click_time).count();
            const bool is_double_click = elapsed_ms < 400 && select == last_click_select &&
                                         std::hypot(x - last_click_x, y - last_click_y) < 10.0f;
            last_click_time = is_double_click ? std::chrono::steady_clock::time_point{} : now;
            last_click_x = x;
            last_click_y = y;
            last_click_select = select;

            if (is_double_click) {
                if (select) clearSelection();
                else removeCursor();
                return;
            }

            // Shift + drag inside the selection: move the whole window (preserving duration)
            if (isShiftDown(mods) && has_selection && normX >= sel_start && normX <= sel_end) {
                drag_mode = DragMode::MoveSelWindow;
                return;
            }

            // Drag a selection endpoint to resize
            if (has_selection) {
                if (std::fabs(x - normToX(L, sel_start)) <= 6.0f) {
                    drag_mode = DragMode::MoveSelStart;
                    return;
                }
                if (std::fabs(x - normToX(L, sel_end)) <= 6.0f) {
                    drag_mode = DragMode::MoveSelEnd;
                    return;
                }
            }

            if (select) {
                drag_mode = DragMode::NewSelection;
            } else {
                drag_mode = DragMode::SeekWave;
                placeCursor(normX, false);
            }
        }
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (!expanded || drag_mode == DragMode::None) return;
        const Lay L = lay();
        if (drag_mode == DragMode::SeekTrack) { seekToNorm((x - L.wx) / L.ww, true); return; }   // whole buffer
        if (drag_mode == DragMode::ZoomStart || drag_mode == DragMode::ZoomEnd || drag_mode == DragMode::ZoomPan) {
            dragZoomBar(L, x);
            return;
        }
        if (drag_mode == DragMode::LaneStart || drag_mode == DragMode::LaneEnd || drag_mode == DragMode::LanePan) {
            dragLaneBar(L, y);
            return;
        }
        if (drag_mode == DragMode::MarkRange) {
            const int c = laneAt(L, std::clamp(y, L.wy, L.wy + L.wh - 0.01f));
            if (c >= 0 && mark_anchor >= 0 && (drag_moved || c != mark_anchor)) {
                drag_moved = true;
                std::set<int> m = drag_marks;
                for (int i = std::min(c, mark_anchor); i <= std::max(c, mark_anchor); ++i) m.insert(i);
                setMarks(std::move(m));
            }
            return;
        }
        // the hand shaking during a click is not a drag
        if (!drag_moved && std::fabs(x - drag_press_px) < 3.0f) return;
        drag_moved = true;
        last_click_time = {};   // a drag is not the first half of a double click
        const float normX = xToNorm(L, x);
        const float min_sel = minSelection();

        switch (drag_mode) {
            case DragMode::SeekWave:
                placeCursor(normX, true);
                break;
            case DragMode::MoveSelWindow: {
                const float span = drag_init_end - drag_init_start;
                const float dNorm = normX - drag_anchor_x;
                const float new_start = std::clamp(drag_init_start + dNorm, 0.0f, 1.0f - span);
                sel_start = new_start;
                sel_end = new_start + span;
                has_selection = true;
                emitSelection();
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            case DragMode::MoveSelStart: {
                sel_start = std::clamp(normX, 0.0f, std::max(0.0f, sel_end - min_sel));
                has_selection = (sel_end - sel_start) >= min_sel * 0.99f;
                emitSelection();
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            case DragMode::MoveSelEnd: {
                sel_end = std::clamp(normX, std::min(1.0f, sel_start + min_sel), 1.0f);
                has_selection = (sel_end - sel_start) >= min_sel * 0.99f;
                emitSelection();
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            case DragMode::NewSelection: {
                sel_start = std::min(drag_anchor_x, normX);
                sel_end = std::max(drag_anchor_x, normX);
                has_selection = (sel_end - sel_start) > min_sel;
                emitSelection();
                repaint(gramsci::LAYER_MAIN);
                break;
            }
            default:
                break;
        }
    }

    void mouseReleased(float x, float, int) {
        scrub_active.store(false, std::memory_order_release);
        // a plain click on a selection handle, without dragging, still places the ruler
        const bool on_handle = drag_mode == DragMode::MoveSelStart || drag_mode == DragMode::MoveSelEnd ||
                               drag_mode == DragMode::MoveSelWindow;
        if (expanded && on_handle && !drag_moved && !last_click_select) placeCursor(xToNorm(lay(), x), false);
        drag_mode = DragMode::None;
        drag_moved = false;
    }

    // Moves the playback ruler to a point of the buffer and keeps it visible. While playing a
    // selection, the point is kept inside it (outside, the playback would stop)
    void placeCursor(float norm, bool dragging = false) {
        double pos = static_cast<double>(std::clamp(norm, 0.0f, 1.0f)) * static_cast<double>(buffer_size);
        if (playing.load(std::memory_order_relaxed) && has_selection) {
            const double s0 = static_cast<double>(sel_start) * buffer_size;
            const double s1 = static_cast<double>(sel_end) * buffer_size;
            pos = std::clamp(pos, s0, std::max(s0, s1 - 1.0));
        }
        if (dragging && canPlay() && pd_getdspstate()) {
            scrub_target.store(pos, std::memory_order_release);
            scrub_active.store(true, std::memory_order_release);
            play_pos.store(pos, std::memory_order_release);
            startAnimClock();
        } else {
            setPlayPosJump(pos);
        }
        cursor_on = true;
        repaint(gramsci::LAYER_MAIN);
    }

    // Takes the ruler off the screen; when stopped, the next playback starts from the beginning
    void removeCursor() {
        scrub_active.store(false, std::memory_order_release);
        cursor_on = false;
        if (!playing.load(std::memory_order_relaxed)) setPlayPosJump(0.0);
        repaint(gramsci::LAYER_MAIN);
    }

    void clearSelection() {
        if (!has_selection) return;
        has_selection = false;
        sel_start = 0.0f;
        sel_end = 1.0f;
        emitSelection();
        repaint(gramsci::LAYER_MAIN);
    }

    void onResized(int w, int h) {
        if (w == expected_w && h == expected_h) return;
        expected_w = w;
        expected_h = h;
        if (h > static_cast<int>(compact_height) + 10) {
            expanded = true;
            // header and transport bar keep their size: below this height they would run over the waveform
            expanded_height = std::max(static_cast<float>(h), minExpandedHeight());
            if (expanded_height > static_cast<float>(h)) sizeTo(static_cast<float>(w), expanded_height);
        } else {
            expanded = false;
        }
        repaint(gramsci::LAYER_ALL);
    }

    static constexpr float kTransportH = 34.0f;           // black bar: position track + buttons
    static constexpr float kTransportMinHeight = 110.0f;  // smallest expanded height with the bar
    static constexpr float kZoomRowH = 12.0f;            // extra row of the zoom scrollbar
    static constexpr float kThumbMin = 18.0f;            // smallest thumb drawn (keeps it grabbable)
    static constexpr double kShortPage = 0.2;            // a shorter remainder joins the previous window
    float transportHeight() const { return kTransportH + (zoombar ? kZoomRowH : 0.0f); }
    float transportMinHeight() const { return kTransportMinHeight + (zoombar ? kZoomRowH : 0.0f); }
    float minExpandedHeight() const { return transport ? transportMinHeight() : 40.0f; }
    // posY: top of the position track row (below the zoom scrollbar, when there is one)
    struct Lay { float wx, wy, ww, wh, tbY, tbH, posY; };
    enum Btn { BtnRec, BtnPlay, BtnStop, BtnLoop };
    struct BtnRect { Btn id; float x, y, s; bool enabled; };
    static constexpr float kBtn = 16.0f;
    static constexpr float kCompactBtn = 14.0f;

    // Transport button: linear icon, shared by the expanded bar and the compact view
    void drawButton(gramsci::Graphics& g, const BtnRect& b, bool is_rec, bool is_play, bool is_pause, bool is_loop) {
        using gramsci::Color;
        const Color ink = barInk();
        const Color dim = ink.withAlpha(0.3f);
        const Color col = b.enabled ? ink.withAlpha(0.85f) : dim;
        switch (b.id) {
            case BtnRec:
                g.setColor(is_rec ? c_rec : col);
                g.drawLucideIcon("circle", b.x, b.y, b.s, 1.4f, is_rec);
                break;
            case BtnPlay:
                if (is_play && !is_pause) {            // playing: pause icon (pause color)
                    g.setColor(b.enabled ? c_pause : dim);
                    const float u = b.s / 24.0f;
                    g.drawLine(b.x + 8.0f * u, b.y + 5.0f * u, b.x + 8.0f * u, b.y + 19.0f * u, 1.6f);
                    g.drawLine(b.x + 16.0f * u, b.y + 5.0f * u, b.x + 16.0f * u, b.y + 19.0f * u, 1.6f);
                } else {                                // stopped/paused: ">" chevron (play color)
                    g.setColor(b.enabled ? c_play : dim);
                    g.drawLucideIcon("chevron-right", b.x, b.y, b.s, 1.6f, false);
                }
                break;
            case BtnStop:
                g.setColor(col);
                g.drawLucideIcon("square", b.x, b.y, b.s, 1.4f, false);
                break;
            case BtnLoop:
                g.setColor(is_loop && b.enabled ? c_play : col);
                g.drawLucideIcon("repeat-2", b.x, b.y, b.s, 1.4f, false);
                break;
        }
    }

    // Compact view with transport: play/pause, stop and loop take the place of the waveform icon
    std::vector<BtnRect> compactButtons() const {
        const float y = (static_cast<float>(height()) - kCompactBtn) * 0.5f;
        float x = 7.0f;
        std::vector<BtnRect> v;
        auto add = [&](Btn id, bool en) { v.push_back({id, x, y, kCompactBtn, en}); x += kCompactBtn + 6.0f; };
        add(BtnPlay, canPlay());
        add(BtnStop, canPlay() || canRecord());
        add(BtnLoop, canPlay());
        return v;
    }

    float compactTitleX() const { return transport ? 7.0f + 3.0f * (kCompactBtn + 6.0f) + 4.0f : 28.0f; }

    std::string titleText() {
        std::string t = displayName(realPrefix());
        if (channels > 1) t += " [" + std::to_string(channels) + " ch]";
        return t;
    }

    // Title of the expanded view: also tells which channels are on screen
    std::string expandedTitle() {
        std::string t = displayName(realPrefix());
        if (channels <= 1) return t;
        const std::string total = std::to_string(channels) + " ch]";
        if (filtered()) return t + " [sel " + std::to_string(sel_lanes.size()) + " / " + total;
        if (!windowed()) return t + " [" + total;
        const auto w = laneWindow();
        return t + " [" + std::to_string(w.first) + "-" + std::to_string(w.first + w.second - 1) + " / " + total;
    }

    // Title of the compact view, shortened so that it never runs under the chevron
    std::string compactTitle() {
        std::string t = titleText();
        const float maxw = static_cast<float>(width()) - compactTitleX() - 20.0f;
        if (textWidth(t, 9.5f) <= maxw) return t;
        while (!t.empty()) {
            while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80) t.pop_back();
            if (!t.empty()) t.pop_back();
            if (textWidth(t + "...", 9.5f) <= maxw) break;
        }
        return t + "...";
    }

    // Optional transport bar: black background, linear icons, global position track aligned with the waveform
    void drawTransport(gramsci::Graphics& g, const Lay& L, bool is_rec, bool is_play, bool is_pause, bool is_loop, float dur_ms) {
        using gramsci::Color;
        const float W = static_cast<float>(width());
        g.setColor(c_bar);
        g.fillRoundedRect(1.0f, L.tbY, W - 2.0f, L.tbH, 5.0f);
        const Color ink = barInk();

        // Position track: same horizontal extent as the waveform
        if (zoombar) drawZoomBar(g, L);

        const float ty = L.posY + 8.0f;
        g.setColor(ink.withAlpha(0.35f));
        g.drawLine(L.wx, ty, L.wx + L.ww, ty, 1.0f);
        g.drawLine(L.wx, ty - 3.0f, L.wx, ty + 3.0f, 1.0f);
        g.drawLine(L.wx + L.ww, ty - 3.0f, L.wx + L.ww, ty + 3.0f, 1.0f);

        // Selection range on the track (the read point can be anywhere, inside or outside)
        if (has_selection && sel_end > sel_start) {
            g.setColor(c_sel);
            g.drawLine(L.wx + sel_start * L.ww, ty, L.wx + sel_end * L.ww, ty, 2.5f);
        }

        // Read point (green, @headcolor): global position, independent of the selection
        const float pos = static_cast<float>(play_pos.load(std::memory_order_relaxed));
        auto marker = [&](float samples, const Color& color) {
            const float frac = buffer_size > 0 ? std::clamp(samples / static_cast<float>(buffer_size), 0.0f, 1.0f) : 0.0f;
            gramsci::transport::drawMarker(g, L.wx + frac * L.ww, ty, color);
        };
        marker(pos, c_head);
        // Write head while recording: both can run at the same time
        if (is_rec) marker(static_cast<float>(rec_pos.load(std::memory_order_relaxed)), c_rechead);

        // Buttons: linear icons
        for (const auto& b : buttons(L)) drawButton(g, b, is_rec, is_play, is_pause, is_loop);

        // Time readout, right aligned
        char t[64];
        const float cur_ms = sr > 0.0f ? pos / sr * 1000.0f : 0.0f;
        if (dur_ms >= 2000.0f) std::snprintf(t, sizeof(t), "%.2f / %.2f s", cur_ms / 1000.0f, dur_ms / 1000.0f);
        else std::snprintf(t, sizeof(t), "%.1f / %.1f ms", cur_ms, dur_ms);
        const float tw = textWidth(t, 8.0f);
        g.setColor(c_bar_ink ? ink : ink.withAlpha(0.8f));      // theme: full textDim
        drawTextCY(g, t, L.wx + L.ww - tw - 2.0f, L.posY + 23.0f, tw + 4.0f, 8.0f);
    }

    // ------------------------------------------------------------------ Waveform cache
    // The waveform is the background layer: it is only computed and painted again when the audio, the
    // view, the size or the looks change. Cursor, selection, header and transport are the top layer.
    //   peaks_  min/max of fixed blocks of each channel, so that a new view never rescans the audio
    //   wave_   the columns (or, zoomed in to samples, the segments) of the current view
    //   scene_  immutable copy of all that the background needs, painted without the state lock
    static constexpr int kPeakBlock = 128;
    struct Peaks { const t_word* data = nullptr; int size = 0; std::vector<float> mn, mx; };
    struct Segment { float x0, v0, x1, v1; };      // x in pixels from the left of the waveform
    struct Lane {
        bool data = false;
        std::vector<float> mn, mx;                 // one per column
        std::vector<Segment> line;                 // used instead when zoomed in to single samples
    };
    struct WaveKey {
        uint64_t data = 0;
        double a = 0.0, b = 0.0;
        float ww = 0.0f;
        std::vector<int> shown;
        bool zoomed = false;
        bool operator==(const WaveKey& o) const {
            return data == o.data && a == o.a && b == o.b && ww == o.ww && shown == o.shown && zoomed == o.zoomed;
        }
    };
    struct Scene {
        int w = 0, h = 0;
        bool expanded = false, border = false;
        Lay L{};
        gramsci::Color bg, edge, header, grid, wave, text, mark;
        std::vector<std::string> names;            // empty when the lanes are too thin for them
        std::vector<bool> marked;                  // one per lane
        bool strip = false;                        // channel strip at the left (several channels)
        bool tint = false;                         // highlight marked lanes (not when only they are shown)
        std::shared_ptr<const std::vector<Lane>> lanes;
    };

    std::vector<Peaks> peaks_;
    bool peaks_stale_ = true;                      // contents changed: read the arrays again
    uint64_t wave_data_ = 1;                       // changes with the peaks and with the arrays shown
    WaveKey wave_key_;
    std::shared_ptr<const std::vector<Lane>> wave_;
    std::shared_ptr<const Scene> scene_;           // std::atomic_load / atomic_store
    std::atomic<uint64_t> rec_count_{0};           // samples written by the DSP
    uint64_t rec_seen_ = 0;                        // ... and already in the peaks
    uint64_t wave_builds_ = 0;                     // times the waveform was computed
    bool scene_expanded_ = false;

    // Pd thread only. The arrays have new contents (or are other arrays)
    void waveChanged() {
        peaks_stale_ = true;
        ++wave_data_;
        syncNode();
    }

    static void minMax(const t_word* vec, int64_t a, int64_t b, float& mn, float& mx) {
        for (int64_t i = a; i < b; ++i) {
            const float v = vec[i].w_float;
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
    }

    // Reads again the blocks that cover [from, to)
    static void scanPeaks(Peaks& p, int64_t from, int64_t to) {
        if (!p.data) return;
        to = std::min<int64_t>(to, p.size);
        for (int64_t k = std::max<int64_t>(0, from) / kPeakBlock; k * kPeakBlock < to; ++k) {
            float mn = 1e9f, mx = -1e9f;
            minMax(p.data, k * kPeakBlock, std::min<int64_t>(p.size, (k + 1) * kPeakBlock), mn, mx);
            p.mn[static_cast<size_t>(k)] = mn;
            p.mx[static_cast<size_t>(k)] = mx;
        }
    }

    // Minimum and maximum of the samples [a, b): whole blocks from the peaks, the ends from the audio
    static void rangeMinMax(const Peaks& p, int64_t a, int64_t b, float& mn, float& mx) {
        const int64_t first = (a + kPeakBlock - 1) / kPeakBlock, last = b / kPeakBlock;
        if (last <= first) { minMax(p.data, a, b, mn, mx); return; }
        minMax(p.data, a, first * kPeakBlock, mn, mx);
        for (int64_t k = first; k < last; ++k) {
            mn = std::min(mn, p.mn[static_cast<size_t>(k)]);
            mx = std::max(mx, p.mx[static_cast<size_t>(k)]);
        }
        minMax(p.data, last * kPeakBlock, b, mn, mx);
    }

    // Where the samples of a channel are now (nullptr, 0: no array)
    void channelData(int c, const t_word*& data, int& size) const {
        t_garray* ga = (c < static_cast<int>(arrays.size())) ? arrays[static_cast<size_t>(c)] : nullptr;
        int n = 0;
        t_word* vec = nullptr;
        if (!ga || !garray_getfloatwords(ga, &n, &vec) || !vec || n <= 0) { vec = nullptr; n = 0; }
        data = vec;
        size = n;
    }

    // Adds what was recorded since the last call: only those blocks are read
    void scanRecorded() {
        const uint64_t count = rec_count_.load(std::memory_order_acquire);
        const uint64_t fresh = count - rec_seen_;
        if (fresh == 0) return;
        rec_seen_ = count;
        ++wave_data_;
        const int64_t size = buffer_size;
        if (static_cast<int64_t>(fresh) >= size) { peaks_stale_ = true; return; }
        const int64_t end = rec_pos.load(std::memory_order_acquire);
        const int64_t start = end - static_cast<int64_t>(fresh);
        for (size_t c = 0; c < peaks_.size(); ++c) {
            Peaks& p = peaks_[c];
            const t_word* data;
            int n;
            channelData(static_cast<int>(c), data, n);
            if (p.data != data || p.size != n) {     // resized or replaced: syncPeaks() reads it whole
                p.data = nullptr;
                p.size = -1;
                continue;
            }
            scanPeaks(p, start, end);
            if (start < 0) scanPeaks(p, start + size, size);     // circular take
        }
    }

    // Brings the peaks up to date with the arrays
    void syncPeaks() {
        scanRecorded();
        peaks_.resize(static_cast<size_t>(channels));
        for (int c = 0; c < channels; ++c) {
            Peaks& p = peaks_[static_cast<size_t>(c)];
            const t_word* vec;
            int size;
            channelData(c, vec, size);
            if (!peaks_stale_ && p.data == vec && p.size == size) continue;
            p.data = vec;
            p.size = size;
            const size_t blocks = static_cast<size_t>((size + kPeakBlock - 1) / kPeakBlock);
            p.mn.assign(blocks, 0.0f);
            p.mx.assign(blocks, 0.0f);
            scanPeaks(p, 0, size);
            ++wave_data_;
        }
        peaks_stale_ = false;
    }

    // One lane per channel in `shown`
    std::shared_ptr<const std::vector<Lane>> buildLanes(float ww, const std::vector<int>& shown) const {
        auto lanes = std::make_shared<std::vector<Lane>>(shown.size());
        const int cols = std::max(2, static_cast<int>(ww));
        for (size_t row = 0; row < shown.size(); ++row) {
            const size_t c = static_cast<size_t>(shown[row]);
            if (c >= peaks_.size()) continue;
            const Peaks& p = peaks_[c];
            Lane& lane = (*lanes)[row];
            if (!p.data) continue;
            lane.data = true;
            const t_word* vec = p.data;
            const int arr_size = p.size;
            const double first = view_start * arr_size, span = viewLen() * arr_size;
            const bool as_line = span < 2.0 * cols;   // zoomed in to single samples: connected line
            if (as_line && zoomed()) {
                const int i0 = std::max(0, static_cast<int>(std::floor(first)));
                const int i1 = std::min(arr_size - 1, static_cast<int>(std::ceil(first + span)));
                auto point = [&](double i, float& px, float& v) {
                    const int i_a = std::clamp(static_cast<int>(std::floor(i)), 0, arr_size - 1);
                    const int i_b = std::min(i_a + 1, arr_size - 1);
                    const float f = static_cast<float>(i - i_a);
                    v = std::clamp(vec[i_a].w_float + f * (vec[i_b].w_float - vec[i_a].w_float), -1.0f, 1.0f);
                    px = static_cast<float>((i - first) / span) * ww;
                };
                for (int i = i0; i < i1; ++i) {   // segments are cut at the edges of the view
                    Segment s{};
                    point(std::max(static_cast<double>(i), first), s.x0, s.v0);
                    point(std::min(static_cast<double>(i + 1), first + span), s.x1, s.v1);
                    if (s.x1 > s.x0) lane.line.push_back(s);
                }
                continue;
            }
            lane.mn.resize(static_cast<size_t>(cols));
            lane.mx.resize(static_cast<size_t>(cols));
            for (int k = 0; k < cols; ++k) {
                const int64_t a = std::min<int64_t>(arr_size - 1, static_cast<int64_t>(first + span * k / cols));
                int64_t b = static_cast<int64_t>(first + span * (k + 1) / cols);
                if (b <= a) b = a + 1;
                if (b > arr_size) b = arr_size;

                float mn = 1e9f, mx = -1e9f;
                rangeMinMax(p, a, b, mn, mx);
                if (mn > mx) { mn = 0.0f; mx = 0.0f; }
                lane.mn[static_cast<size_t>(k)] = std::clamp(mn, -1.0f, 1.0f);
                lane.mx[static_cast<size_t>(k)] = std::clamp(mx, -1.0f, 1.0f);
            }
        }
        return lanes;
    }

    // Pd thread, before each frame: computes the waveform if something it shows changed
    uint32_t prepareRender(uint32_t mask) {
        if (expanded && !scene_expanded_) waveChanged();   // opening the view reads the arrays again
        auto old = std::atomic_load(&scene_);
        const Lay L = lay();
        const std::vector<int> shown = shownLanes();
        if (expanded) {
            syncPeaks();
            const WaveKey key{wave_data_, view_start, view_end, L.ww, shown, zoomed()};
            if (!wave_ || !(key == wave_key_)) {
                wave_ = buildLanes(L.ww, shown);
                wave_key_ = key;
                ++wave_builds_;
                mask |= gramsci::LAYER_BACKGROUND;
            }
        }
        scene_expanded_ = expanded;
        if (!old || old->w != width() || old->h != height() || old->expanded != expanded)
            mask |= gramsci::LAYER_BACKGROUND;
        if (!(mask & gramsci::LAYER_BACKGROUND)) return mask;

        auto s = std::make_shared<Scene>();
        s->w = width();
        s->h = height();
        s->expanded = expanded;
        s->border = !isPlugDataBackend();
        s->L = L;
        s->bg = c_bg; s->edge = c_border; s->header = c_header; s->grid = c_grid; s->wave = c_wave; s->text = c_text;
        s->mark = c_sel;
        if (expanded) {
            s->lanes = wave_;
            s->strip = channels > 1;
            s->tint = !filtered();
            for (int c : shown) s->marked.push_back(marks.count(c) > 0);
            if (L.wh / static_cast<float>(shown.size()) >= kNameMinLane)
                for (int c : shown) s->names.push_back(displayName(channelRealName(c)));
        }
        std::atomic_store(&scene_, std::shared_ptr<const Scene>(std::move(s)));
        return mask;
    }

    bool backgroundNeedsLock() const { return false; }     // it only reads scene_

    // Background layer: plane, header strip, grid and the waveform lanes
    void drawBackground(gramsci::Graphics& g) {
        const auto s = std::atomic_load(&scene_);
        if (!s) return;
        const float W = static_cast<float>(s->w), H = static_cast<float>(s->h);

        g.setColor(s->bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        if (s->border) {
            g.setColor(s->edge);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
        }
        if (!s->expanded || !s->lanes) return;

        const float rulerH = 17.0f;
        const float wx = s->L.wx, wy = s->L.wy, ww = s->L.ww, wh = s->L.wh;

        // Header background
        g.setColor(s->header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, rulerH, 5.0f);

        // Divider between ruler and waveform
        g.setColor(s->edge.withAlpha(0.5f));
        g.drawLine(1.0f, rulerH, W - 1.0f, rulerH, 1.0f);

        // Vertical grid lines through the waveforms
        g.setColor(s->grid);
        for (int d = 0; d <= kDivisions; ++d) {
            const float gx = wx + static_cast<float>(d) / static_cast<float>(kDivisions) * ww;
            g.drawLine(gx, wy, gx, wy + wh, 1.0f);
        }

        // Stacked waveform lanes
        const int count = static_cast<int>(s->lanes->size());
        const float laneH = wh / static_cast<float>(std::max(1, count));
        for (int c = 0; c < count; ++c) {
            const Lane& lane = (*s->lanes)[static_cast<size_t>(c)];
            const float ly = wy + static_cast<float>(c) * laneH;

            // Lane divider (left out, with the zero line and the name, when the lanes get too thin)
            if (c > 0 && laneH >= 4.0f) {
                g.setColor(s->edge.withAlpha(0.4f));
                g.drawLine(wx, ly, wx + ww, ly, 1.0f);
            }

            // Channel strip and highlight of the marked channels
            const bool marked = c < static_cast<int>(s->marked.size()) && s->marked[static_cast<size_t>(c)];
            if (s->strip) {
                g.setColor(marked ? s->mark : s->edge);
                g.fillRect(wx - 7.0f, ly + (laneH >= 3.0f ? 0.5f : 0.0f), 4.0f,
                           laneH >= 3.0f ? laneH - 1.0f : std::max(1.0f, laneH));
            }
            if (marked && s->tint) {
                g.setColor(s->mark.withAlpha(0.09f));
                g.fillRect(wx, ly, ww, std::max(1.0f, laneH));
            }

            // Center zero line
            const float mid = ly + laneH * 0.5f;
            const float half = std::max(1.0f, laneH * 0.5f - 1.0f);
            if (laneH >= 4.0f) {
                g.setColor(s->wave.withAlpha(0.22f));
                g.drawLine(wx, mid, wx + ww, mid, 1.0f);
            }

            // Channel badge
            if (c < static_cast<int>(s->names.size())) {
                const std::string& name = s->names[static_cast<size_t>(c)];
                const float ny = ly + std::min(6.0f, laneH * 0.5f);
                if (marked) {
                    g.setColor(s->mark.withAlpha(0.35f));
                    g.fillRoundedRect(wx + 1.0f, ny - 5.0f, std::min(90.0f, textWidth(name, 7.5f)) + 6.0f, 10.0f, 3.0f);
                }
                g.setColor(s->text.withAlpha(marked ? 1.0f : 0.5f));
                drawTextCY(g, name, wx + 4.0f, ny, 90.0f, 7.5f);
            }

            if (!lane.data) {
                g.setColor(s->text.withAlpha(0.35f));
                drawTextCY(g, "[no data]", wx + ww * 0.5f - 20.0f, mid, 60.0f, 8.0f);
                continue;
            }
            g.setColor(s->wave);
            for (const Segment& l : lane.line)
                g.drawLine(wx + l.x0, mid - l.v0 * half, wx + l.x1, mid - l.v1 * half, 1.0f);
            for (size_t k = 0; k < lane.mn.size(); ++k) {
                float y1 = mid - lane.mx[k] * half;
                float y2 = mid - lane.mn[k] * half;
                if (y2 - y1 < 1.0f) { y1 -= 0.5f; y2 += 0.5f; }
                g.drawLine(wx + static_cast<float>(k), y1, wx + static_cast<float>(k), y2, 1.0f);
            }
        }
    }

    static gramsci::Color polyVoiceColor(const gramsci::poly::VoiceId& id, bool dark) {
        using gramsci::Color;
        static const Color kDarkPal[12] = {
            Color( 66, 200, 145), // emerald
            Color(245, 130,  75), // coral orange
            Color(100, 175, 250), // sky blue
            Color(235,  95, 165), // rose magenta
            Color(240, 200,  70), // amber gold
            Color(165, 125, 245), // violet
            Color( 70, 210, 215), // cyan
            Color(165, 220,  85), // lime
            Color(245,  95,  95), // crimson
            Color(115, 145, 250), // periwinkle
            Color(230, 140, 220), // orchid
            Color( 95, 220, 175)  // mint
        };
        static const Color kLightPal[12] = {
            Color( 24, 150,  96), // emerald
            Color(215,  95,  35), // coral orange
            Color( 40, 118, 210), // sky blue
            Color(195,  50, 125), // rose magenta
            Color(195, 145,  15), // amber gold
            Color(125,  75, 210), // violet
            Color( 20, 155, 165), // cyan
            Color(110, 165,  30), // lime
            Color(205,  55,  55), // crimson
            Color( 65,  95, 205), // periwinkle
            Color(175,  75, 165), // orchid
            Color( 35, 160, 120)  // mint
        };
        const size_t idx = (!id.is_sym && id.num >= 0)
            ? (static_cast<size_t>(id.num) % 12u)
            : (static_cast<size_t>(id.hash()) % 12u);
        return dark ? kDarkPal[idx] : kLightPal[idx];
    }

    // ------------------------------------------------------------------ Drawing (top layer)
    static constexpr int kDivisions = 4;               // time ruler and grid

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());

        const float dur_ms = sr > 0.0f ? (static_cast<float>(buffer_size) / sr) * 1000.0f : 0.0f;
        const bool is_rec = recording.load(std::memory_order_relaxed);
        const bool is_play = playing.load(std::memory_order_relaxed);
        const bool is_pause = paused.load(std::memory_order_relaxed);
        const bool is_loop = play_loop.load(std::memory_order_relaxed);

        if (!expanded) {
            // --- Compact mode: elegant status bar ---
            const float cy = H * 0.5f;

            if (transport) {
                for (const auto& b : compactButtons()) drawButton(g, b, is_rec, is_play, is_pause, is_loop);
            } else {
                // Mini waveform icon
                g.setColor(c_wave);
                g.drawLine(8.0f, cy - 3.0f, 8.0f, cy + 3.0f, 1.5f);
                g.drawLine(12.0f, cy - 6.0f, 12.0f, cy + 6.0f, 1.5f);
                g.drawLine(16.0f, cy - 4.0f, 16.0f, cy + 4.0f, 1.5f);
                g.drawLine(20.0f, cy - 7.0f, 20.0f, cy + 7.0f, 1.5f);
            }

            // Buffer name & channel count
            const float title_x = compactTitleX();
            const std::string title = compactTitle();
            const float title_w = textWidth(title, 9.5f);
            g.setColor(c_text);
            drawTextCY(g, title, title_x, cy, title_w + 4.0f, 9.5f);

            // Size / duration info: full, duration only, or hidden, depending on the free width
            char full[64], brief[32];
            if (dur_ms >= 2000.0f) {
                std::snprintf(full, sizeof(full), "%d smp (%.2f s)", buffer_size, dur_ms / 1000.0f);
                std::snprintf(brief, sizeof(brief), "%.2f s", dur_ms / 1000.0f);
            } else {
                std::snprintf(full, sizeof(full), "%d smp (%.1f ms)", buffer_size, dur_ms);
                std::snprintf(brief, sizeof(brief), "%.1f ms", dur_ms);
            }
            // room reserved for the status indicators (with transport the buttons already show play and loop)
            const float status_w = transport ? (is_rec ? 14.0f : 0.0f)
                                             : (is_rec ? 12.0f : 0.0f) + (is_play ? 12.0f : 0.0f) + (is_loop ? 12.0f : 0.0f);
            const float room = W - 26.0f - status_w - (title_x + title_w + 8.0f);
            const char* info = textWidth(full, 8.5f) <= room ? full : (textWidth(brief, 8.5f) <= room ? brief : "");
            const float tw = *info ? textWidth(info, 8.5f) : 0.0f;
            if (*info) drawTextCY(g, info, W - 26.0f - tw, cy, tw + 4.0f, 8.5f);

            // Downward expand chevron
            g.setColor(c_text.withAlpha(0.6f));
            g.drawLine(W - 14.0f, cy - 2.0f, W - 11.0f, cy + 2.0f, 1.5f);
            g.drawLine(W - 11.0f, cy + 2.0f, W - 8.0f, cy - 2.0f, 1.5f);

            // Status indicators using clean icons
            float cur_rx = W - 32.0f - tw - 8.0f;
            if (is_rec) {
                g.setColor(c_rec);
                g.fillEllipse(cur_rx - 7.0f, cy - 3.5f, 7.0f, 7.0f);
                cur_rx -= 12.0f;
            }
            if (is_play && !transport) {
                g.setColor(is_pause ? c_pause : c_play);
                g.drawLucideIcon(is_pause ? "pause" : "play", cur_rx - 8.0f, cy - 4.0f, 8.0f, 1.2f, true);
                cur_rx -= 12.0f;
            }
            if (is_loop && !transport) {
                g.setColor(c_play);
                g.drawLucideIcon("repeat-2", cur_rx - 9.0f, cy - 4.5f, 9.0f, 1.2f, false);
            }
        } else {
            // --- Expanded mode: spat.2d-style 17px header + stacked channel lanes ---
            const float rulerH = 17.0f;
            const float pad = 6.0f;
            const Lay L = lay();
            const float wx = L.wx, wy = L.wy, ww = L.ww, wh = L.wh;

            g.setColor(c_header);
            g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, rulerH, 5.0f);
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, rulerH, W - 1.0f, rulerH, 1.0f);

            // Object name ("gr.buf~") + buffer title
            const float cy_h = rulerH * 0.5f;
            const float nw = drawObjectName(g, "gr.buf~", 8.0f, cy_h, 8.5f, c_text, c_header);
            const std::string title = expandedTitle();
            const float titleW = textWidth(title, 8.5f);
            const float tx = 8.0f + nw + 6.0f;
            if (tx + titleW <= W - 26.0f) {
                g.setColor(c_text.withAlpha(0.8f));
                drawTextCY(g, title, tx, cy_h, titleW + 4.0f, 8.5f);
            }

            // Right status icons (compact, no text collision!)
            float icon_rx = W - 24.0f;
            for (const auto& ic : headerIcons()) {
                const float iy = rulerH * 0.5f - kHdrIcon * 0.5f;
                if (ic.id == IconSelection) {
                    g.setColor(sel_view ? c_play : c_text.withAlpha(0.7f));
                    g.drawLucideIcon("focus", ic.x, iy, kHdrIcon, 1.3f, false);
                } else {
                    g.setColor(c_text.withAlpha(0.7f));
                    g.drawLucideIcon(windowed() || filtered() ? "chevrons-up-down" : "chevrons-down-up",
                                     ic.x, iy, kHdrIcon, 1.3f, false);
                }
                icon_rx = ic.x - 5.0f;
            }
            if (is_rec) {
                g.setColor(c_rec);
                g.fillEllipse(icon_rx - 6.0f, rulerH * 0.5f - 3.0f, 6.0f, 6.0f);
                icon_rx -= 12.0f;
            }
            if (is_play) {
                g.setColor(is_pause ? c_pause : c_play);
                g.drawLucideIcon(is_pause ? "pause" : "play", icon_rx - 8.0f, rulerH * 0.5f - 4.0f, 8.0f, 1.2f, true);
                icon_rx -= 13.0f;
            }
            if (is_loop) {
                g.setColor(c_play);
                g.drawLucideIcon("repeat-2", icon_rx - 9.0f, rulerH * 0.5f - 4.5f, 9.0f, 1.2f, false);
                icon_rx -= 14.0f;
            }

            // Upward collapse chevron (click target at top right)
            g.setColor(c_text.withAlpha(0.7f));
            g.drawLine(W - 14.0f, rulerH * 0.5f + 2.0f, W - 11.0f, rulerH * 0.5f - 2.0f, 1.5f);
            g.drawLine(W - 11.0f, rulerH * 0.5f - 2.0f, W - 8.0f, rulerH * 0.5f + 2.0f, 1.5f);

            // Time ruler labels (strictly bounded to avoid overlap)
            const float min_ruler_x = tx + titleW + 6.0f;   // the title starts after the object name
            const float max_ruler_x = icon_rx - 8.0f;

            for (int div = 0; div <= kDivisions; ++div) {
                const float frac = static_cast<float>(div) / static_cast<float>(kDivisions);
                const float gx = wx + frac * ww;
                const float t = static_cast<float>((view_start + frac * viewLen()) * dur_ms);
                const float view_ms = static_cast<float>(viewLen() * dur_ms);   // more digits when zoomed in
                char lbl[32];
                if (dur_ms >= 2000.0f) {
                    const int digits = view_ms >= 400.0f ? 2 : (view_ms >= 40.0f ? 3 : 4);
                    std::snprintf(lbl, sizeof(lbl), "%.*fs", digits, t / 1000.0f);
                } else {
                    std::snprintf(lbl, sizeof(lbl), "%.*fms", view_ms >= 4.0f ? 1 : 3, t);
                }
                const float lw = textWidth(lbl, 7.5f);
                float lx = (div == 0) ? gx : (div == kDivisions) ? gx - lw : gx - lw * 0.5f;

                // Draw ONLY if within safe bounds, completely avoiding any overlapping text
                if (lx >= min_ruler_x && (lx + lw) <= max_ruler_x) {
                    g.setColor(c_text.withAlpha(0.75f));
                    drawTextCY(g, lbl, lx, rulerH * 0.5f, lw + 4.0f, 7.5f);
                }
            }

            // Multi-channel selection overlay (spans ALL channels simultaneously)
            if (has_selection && sel_end > sel_start && sel_end > view_start && sel_start < view_end) {
                const float sx0 = normToX(L, std::max<double>(sel_start, view_start));
                const float sx1 = normToX(L, std::min<double>(sel_end, view_end));
                const float sw = std::max(1.0f, sx1 - sx0);

                // Translucent golden selection area
                g.setColor(c_sel.withAlpha(0.20f));
                g.fillRect(sx0, wy, sw, wh);

                // Boundary lines and grab handles, only for the ends inside the view
                g.setColor(c_sel);
                for (const double edge : {static_cast<double>(sel_start), static_cast<double>(sel_end)}) {
                    if (!inView(edge)) continue;
                    const float ex = normToX(L, edge);
                    g.drawLine(ex, wy, ex, wy + wh, 1.5f);
                    g.fillRect(ex - 2.0f, wy, 4.0f, 6.0f);
                }
            }

            // Playhead lines & Polyphonic voices (colored slice, envelope curve, playhead and optional ID pill)
            auto cursor = [&](double samples, const gramsci::Color& color) {
                const double frac = std::clamp(samples / buffer_size, 0.0, 1.0);
                if (!inView(frac)) return;
                const float px = normToX(L, frac);
                g.setColor(color);
                g.drawLine(px, wy, px, wy + wh, 1.5f);
            };
            if (is_rec && buffer_size > 0) cursor(rec_pos.load(std::memory_order_relaxed), c_rec_cursor.value_or(c_rechead));
            if ((is_play || cursor_on) && buffer_size > 0) {
                cursor(play_pos.load(std::memory_order_relaxed), is_pause ? c_pause : c_play_cursor.value_or(c_head));
            }
            if (ext_heads && node_ && buffer_size > 0) {
                const void* w = node_->writer.load(std::memory_order_relaxed);
                if (w && w != this) cursor(node_->write_pos.load(std::memory_order_relaxed), c_rec_cursor.value_or(c_rechead));
                for (const auto& r : node_->readers) {
                    const uint8_t st = r.state.load(std::memory_order_relaxed);
                    if (!r.owner.load(std::memory_order_relaxed) || st == gramsci::buffer::ReaderIdle) continue;
                    cursor(static_cast<double>(r.pos.load(std::memory_order_relaxed)) * buffer_size,
                           st == gramsci::buffer::ReaderPaused ? c_pause : c_play_cursor.value_or(c_head));
                }
            }
            if (buffer_size > 0 && (poly_mode || poly_pool.anyActive())) {
                int activeCount = 0;
                for (const auto& v : poly_pool.voices) {
                    if (v.active.load(std::memory_order_relaxed) && !v.id.shadow) ++activeCount;
                }
                const bool showPills = (activeCount > 0 && activeCount <= 8);

                for (const auto& v : poly_pool.voices) {
                    if (!v.active.load(std::memory_order_acquire) || v.id.shadow) continue;
                    const gramsci::Color vCol = v.paused ? c_pause : polyVoiceColor(v.id, dark_theme);
                    const double s0 = std::clamp(static_cast<double>(v.norm_start), 0.0, 1.0);
                    const double s1 = std::clamp(static_cast<double>(v.norm_end), s0, 1.0);

                    // 1. Slice box & envelope curve over [s0 .. s1]
                    if (s1 > view_start && s0 < view_end && s1 > s0) {
                        const double vis0 = std::max(s0, view_start);
                        const double vis1 = std::min(s1, view_end);
                        const float sx0 = normToX(L, vis0);
                        const float sx1 = normToX(L, vis1);
                        const float sw = std::max(1.0f, sx1 - sx0);

                        // Translucent slice highlight box
                        g.setColor(vCol.withAlpha(dark_theme ? 0.14f : 0.12f));
                        g.fillRect(sx0, wy, sw, wh);

                        // Slice boundary lines
                        g.setColor(vCol.withAlpha(0.45f));
                        if (inView(s0)) g.drawLine(normToX(L, s0), wy, normToX(L, s0), wy + wh, 1.0f);
                        if (inView(s1)) g.drawLine(normToX(L, s1), wy, normToX(L, s1), wy + wh, 1.0f);

                        // Envelope curve sampled across the visible slice width (respecting playback direction)
                        const int segs = std::clamp(static_cast<int>(sw / 3.0f), 12, 36);
                        const double sliceSpan = std::max(1e-6, s1 - s0);
                        const double sliceFrames = sliceSpan * static_cast<double>(buffer_size);
                        const double absRate = std::max(1e-4, std::fabs(static_cast<double>(v.rate)));
                        const bool rev = (v.rate < 0.0f);
                        const float envTop = wy + 2.0f;
                        const float envBot = wy + wh - 1.0f;
                        const float envSpanH = std::max(2.0f, envBot - envTop);
                        const float gainClamp = std::clamp(v.gain, 0.0f, 1.5f);

                        gramsci::Path fillP;
                        gramsci::Path strokeP;
                        fillP.moveTo(sx0, envBot);
                        for (int k = 0; k <= segs; ++k) {
                            const float t = static_cast<float>(k) / static_cast<float>(segs);
                            const float px = sx0 + t * sw;
                            const double normPos = vis0 + static_cast<double>(t) * (vis1 - vis0);
                            const float rel = static_cast<float>(std::clamp((normPos - s0) / sliceSpan, 0.0, 1.0));
                            const float u = rev ? (1.0f - rel) : rel;
                            const float eVal = std::clamp(
                                gramsci::poly::evalEnvVis(v.env, v.vis_env_lut, u, sliceFrames, absRate, sr) * gainClamp,
                                0.0f, 1.0f);
                            const float py = envBot - eVal * envSpanH;
                            fillP.lineTo(px, py);
                            if (k == 0) strokeP.moveTo(px, py);
                            else strokeP.lineTo(px, py);
                        }
                        fillP.lineTo(sx0 + sw, envBot);
                        fillP.close();

                        g.setColor(vCol.withAlpha(dark_theme ? 0.16f : 0.14f));
                        g.fillPath(fillP);
                        g.setColor(vCol.withAlpha(0.85f));
                        g.strokePath(strokeP, 1.3f);
                    }

                    // 2. Voice playhead needle & optional ID pill
                    const double headNorm = std::clamp(static_cast<double>(v.vis_norm.load(std::memory_order_relaxed)), 0.0, 1.0);
                    if (inView(headNorm)) {
                        const float px = normToX(L, headNorm);
                        g.setColor(vCol.withAlpha(0.95f));
                        g.drawLine(px, wy, px, wy + wh, 1.5f);

                        if (showPills && wh >= 24.0f) {
                            std::string lbl = v.id.toString();
                            if (lbl.size() > 7) lbl = lbl.substr(0, 7);
                            const float tw = textWidth(lbl, 7.0f);
                            const float pw = tw + 6.0f;
                            const float ph = 10.0f;
                            const float pillX = std::clamp(px - pw * 0.5f, wx + 1.0f, std::max(wx + 1.0f, wx + ww - pw - 1.0f));
                            const float pillY = wy + 2.0f;
                            g.setColor(vCol.withAlpha(0.88f));
                            g.fillRoundedRect(pillX, pillY, pw, ph, 2.5f);
                            g.setColor(dark_theme ? gramsci::Color(18, 20, 26) : gramsci::Color(250, 250, 252));
                            drawTextCY(g, lbl, pillX + 3.0f, pillY + ph * 0.5f, tw + 4.0f, 7.0f);
                        }
                    }
                }
            }

            if (laneBar()) drawLaneBar(g, L);
            if (transport) drawTransport(g, L, is_rec, is_play, is_pause, is_loop, dur_ms);
        }
    }

    // ------------------------------------------------------------------ Transport actions
    // Shared by the messages (record/play/stop) and by the transport bar buttons.
    void actRecord(bool start) {
        if (start) {
            if (node_ && !node_->claimWriter(this)) {
                pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: '%s' is already being recorded by another object", prefix.c_str());
                return;
            }
            scanRecorded();     // what is left of the previous take, before the head goes back
            file_sr = 0.0f;
            syncNode();
            rec_pos.store(0, std::memory_order_release);
            rec_wrapped.store(false, std::memory_order_release);
            recording.store(true, std::memory_order_release);
            startAnimClock();
        } else {
            const bool was = recording.exchange(false, std::memory_order_acq_rel);
            if (node_) node_->releaseWriter(this);
            for (auto* ga : arrays) if (ga) garray_redraw(ga);
            if (was && loop_rec.load()) {
                // circular take: report where the head stopped (oldest sample = this position once wrapped)
                t_atom a[3];
                SETSYMBOL(&a[0], gensym("stopped"));
                SETFLOAT(&a[1], static_cast<t_float>(rec_pos.load()));
                SETFLOAT(&a[2], rec_wrapped.load() ? 1.0f : 0.0f);
                outletAnything(ctrlOutletIdx(), gensym("record"), 3, a);
            }
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void actPlay(bool start) {
        if (start) {
            const double s_start = has_selection ? (static_cast<double>(sel_start) * static_cast<double>(buffer_size)) : 0.0;
            const double s_end = has_selection ? (static_cast<double>(sel_end) * static_cast<double>(buffer_size)) : static_cast<double>(buffer_size);
            double cur = play_pos.load(std::memory_order_relaxed);
            if (cur < s_start || cur >= s_end) {
                setPlayPosJump(s_start);
            }
            paused.store(false, std::memory_order_release);
            playing.store(true, std::memory_order_release);
            followPlayhead();
            startAnimClock();
        } else {
            playing.store(false, std::memory_order_release);
            paused.store(false, std::memory_order_release);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void actStop() {
        recording.store(false, std::memory_order_release);
        if (node_) node_->releaseWriter(this);
        playing.store(false, std::memory_order_release);
        paused.store(false, std::memory_order_release);
        scrub_active.store(false, std::memory_order_release);
        poly_pool.stopAll();
        setPlayPosJump(0.0);
        cursor_on = false;
        for (auto* ga : arrays) if (ga) garray_redraw(ga);
        repaint(gramsci::LAYER_MAIN);
    }

    // Play button: play -> pause -> resume
    void actTogglePlay() {
        if (!playing.load()) { actPlay(true); return; }
        if (paused.load()) {
            paused.store(false, std::memory_order_release);
            startAnimClock();
        } else {
            paused.store(true, std::memory_order_release);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ Layout (shared by draw and mouse)

    Lay lay() const {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float pad = 6.0f, rulerH = 17.0f;
        Lay L;
        L.wx = pad + (channels > 1 ? kStripW : 0.0f);
        L.wy = rulerH + 3.0f;
        L.ww = std::max(10.0f, W - L.wx - pad - (laneBar() ? kLaneBarW : 0.0f));
        L.tbH = transport ? transportHeight() : 0.0f;
        L.tbY = H - 1.0f - L.tbH;
        L.posY = L.tbY + (zoombar ? kZoomRowH : 0.0f);
        L.wh = transport ? std::max(10.0f, L.tbY - 3.0f - L.wy) : std::max(10.0f, H - pad - L.wy);
        return L;
    }


    std::vector<BtnRect> buttons(const Lay& L) const {
        std::vector<BtnRect> v;
        float x = L.wx + 2.0f;
        const float y = L.posY + 15.0f;
        auto add = [&](Btn id, bool en) { v.push_back({id, x, y, kBtn, en}); x += kBtn + 10.0f; };
        if (canRecord()) add(BtnRec, true);
        add(BtnPlay, canPlay());
        add(BtnStop, canPlay() || canRecord());
        add(BtnLoop, canPlay());
        return v;
    }

    void pressButton(Btn id) {
        switch (id) {
            case BtnRec: actRecord(!recording.load()); break;
            case BtnPlay: actTogglePlay(); break;
            case BtnStop: actStop(); break;
            case BtnLoop: {
                const bool next = !play_loop.load();
                play_loop.store(next, std::memory_order_release);
                poly_pool.setGlobalLoop(next);
                repaint(gramsci::LAYER_MAIN);
                break;
            }
        }
    }

    void seekToNorm(float norm, bool dragging = false) {
        const double pos = static_cast<double>(std::clamp(norm, 0.0f, 1.0f)) * static_cast<double>(buffer_size);
        if (dragging && canPlay() && pd_getdspstate()) {
            scrub_target.store(pos, std::memory_order_release);
            scrub_active.store(true, std::memory_order_release);
            play_pos.store(pos, std::memory_order_release);
            startAnimClock();
        } else {
            setPlayPosJump(pos);
        }
        cursor_on = true;
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ Zoom
    double viewLen() const { return view_end - view_start; }
    bool zoomed() const { return page_len < 1.0 - 1e-9; }
    bool inView(double n) const { return n >= view_start - 1e-9 && n <= view_end + 1e-9; }
    float xToNorm(const Lay& L, float x) const {
        return static_cast<float>(view_start + std::clamp((x - L.wx) / L.ww, 0.0f, 1.0f) * viewLen());
    }
    float normToX(const Lay& L, double n) const {
        return L.wx + static_cast<float>((n - view_start) / viewLen()) * L.ww;
    }
    // smallest selection made with the mouse: a few pixels of the view, never less than one sample
    float minSelection() const {
        return static_cast<float>(std::max(0.005 * viewLen(), 1.0 / std::max(1, buffer_size)));
    }
    double minZoom() const { return std::min(1.0, 32.0 / std::max(1, buffer_size)); }   // 32 samples

    void emitZoom() {
        const double dur_ms = sr > 0.0f ? static_cast<double>(buffer_size) / sr * 1000.0 : 0.0;
        t_atom a[4];
        SETFLOAT(&a[0], static_cast<t_float>(view_start));
        SETFLOAT(&a[1], static_cast<t_float>(view_end));
        SETFLOAT(&a[2], static_cast<t_float>(view_start * dur_ms));
        SETFLOAT(&a[3], static_cast<t_float>(view_end * dur_ms));
        outletAnything(ctrlOutletIdx(), gensym("zoom"), 4, a);
    }

    // Moves the view and reports it. An unchanged view reports nothing (two linked tracks do not loop)
    bool showRange(double a, double b) {
        if (static_cast<float>(a) == static_cast<float>(view_start) &&
            static_cast<float>(b) == static_cast<float>(view_end)) return false;
        view_start = a;
        view_end = b;
        return true;
    }

    // Window chosen by the user (scrollbar or message). report = false: no outlet message (changes
    // made outside the Pd thread)
    void setZoom(double a, double b, bool report = true) {
        a = std::clamp(a, 0.0, 1.0);
        b = std::clamp(b, 0.0, 1.0);
        if (b < a) std::swap(a, b);
        if (b - a < minZoom()) {
            b = std::min(1.0, a + minZoom());
            a = b - minZoom();
        }
        if (!showRange(a, b)) {
            // asking for the whole buffer also ends the zoom when the view already shows all of it
            if (a == 0.0 && b == 1.0) { home_start = 0.0; page_len = 1.0; }
            return;
        }
        home_start = a;
        page_len = b - a;
        if (report) emitZoom();
        repaint(gramsci::LAYER_ALL);
    }

    // While playing, keeps the playback cursor on screen: the next window of the same size when it
    // runs past the edge, or the window that holds it when it is anywhere else. The windows are
    // counted from the start of the played range; the last one ends at the end of the buffer
    void followPlayhead() {
        if (!zoomed() || buffer_size <= 0 || drag_mode != DragMode::None) return;
        if (!playing.load(std::memory_order_relaxed) || paused.load(std::memory_order_relaxed)) return;

        const double n = buffer_size;
        const double r0 = has_selection ? sel_start : 0.0;
        const double r1 = has_selection ? sel_end : 1.0;
        // between two DSP blocks the position may stand just past the range, about to wrap
        const double p = std::clamp(play_pos.load(std::memory_order_relaxed) / n, r0, std::max(r0, r1 - 1.0 / n));
        if (p >= view_start - 1e-7 && (p < view_end || view_end >= 1.0)) return;

        const double len = page_len, tail = kShortPage * len;
        double a, b;
        if (play_speed.load(std::memory_order_relaxed) >= 0.0f) {
            const bool next = p >= view_end && p < view_end + len;
            a = next ? view_end : r0 + std::floor((p - r0) / len + 1e-6) * len;
            if (1.0 - a < tail) a = std::max(0.0, next ? view_start : a - len);
            b = a + len;
            if (1.0 - b < tail) b = 1.0;
        } else {                                        // playing backwards: mirrored
            const bool next = p < view_start && p >= view_start - len;
            b = next ? view_start : r1 - std::floor((r1 - p) / len + 1e-6) * len;
            if (b < tail) b = std::min(1.0, next ? view_end : b + len);
            a = b - len;
            if (a < tail) a = 0.0;
        }
        if (showRange(a, b)) emitZoom();
    }

    // Thumb of the zoom scrollbar, in pixels (never too narrow to grab)
    void zoomThumb(const Lay& L, float& x0, float& x1) const {
        x0 = L.wx + static_cast<float>(view_start) * L.ww;
        x1 = L.wx + static_cast<float>(view_end) * L.ww;
        if (x1 - x0 < kThumbMin) {
            const float c = std::clamp((x0 + x1) * 0.5f, L.wx + kThumbMin * 0.5f,
                                       std::max(L.wx + kThumbMin * 0.5f, L.wx + L.ww - kThumbMin * 0.5f));
            x0 = c - kThumbMin * 0.5f;
            x1 = c + kThumbMin * 0.5f;
        }
    }

    // Handles resize, the thumb moves, a click outside centers the window there, double click shows all
    void pressZoomBar(const Lay& L, float x, float y) {
        auto now = std::chrono::steady_clock::now();
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_bar_click_time).count();
        const bool double_click = elapsed_ms < 400 && std::hypot(x - last_bar_click_x, y - last_bar_click_y) < 10.0f;
        last_bar_click_time = now;
        last_bar_click_x = x;
        last_bar_click_y = y;
        if (double_click) { setZoom(0.0, 1.0); return; }

        float x0, x1;
        zoomThumb(L, x0, x1);
        if (x >= x0 - 3.0f && x <= x0 + 5.0f) drag_mode = DragMode::ZoomStart;
        else if (x >= x1 - 5.0f && x <= x1 + 3.0f) drag_mode = DragMode::ZoomEnd;
        else {
            drag_mode = DragMode::ZoomPan;
            if (x < x0 || x > x1) {
                const double len = page_len;
                const double a = std::clamp((x - L.wx) / L.ww - len * 0.5, 0.0, 1.0 - len);
                setZoom(a, a + len);
            }
        }
        drag_anchor_x = (x - L.wx) / L.ww;
        drag_init_zoom_start = view_start;
        drag_init_zoom_end = view_end;
    }

    void dragZoomBar(const Lay& L, float x) {
        const double d = (x - L.wx) / L.ww - drag_anchor_x;
        if (std::fabs(d) * L.ww > 2.0) last_bar_click_time = {};   // a drag is not the first half of a double click
        const double a = drag_init_zoom_start, b = drag_init_zoom_end;
        if (drag_mode == DragMode::ZoomStart) {
            setZoom(std::clamp(a + d, 0.0, std::max(0.0, b - minZoom())), b);
        } else if (drag_mode == DragMode::ZoomEnd) {
            setZoom(a, std::clamp(b + d, std::min(1.0, a + minZoom()), 1.0));
        } else if (d != 0.0) {   // pan
            const double len = page_len;
            const double s = std::clamp(a + d, 0.0, 1.0 - len);
            setZoom(s, s + len);
        }
    }

    void drawZoomBar(gramsci::Graphics& g, const Lay& L) {
        const gramsci::Color ink = barInk();
        const float y = L.tbY + 3.0f, h = 8.0f;
        g.setColor(ink.withAlpha(0.15f));
        g.fillRoundedRect(L.wx, y, L.ww, h, h * 0.5f);
        float x0, x1;
        zoomThumb(L, x0, x1);
        g.setColor(ink.withAlpha(0.45f));
        g.fillRoundedRect(x0, y, x1 - x0, h, h * 0.5f);
        g.setColor(ink);                                    // handles
        g.fillRect(x0 + 2.5f, y + 2.0f, 1.5f, h - 4.0f);
        g.fillRect(x1 - 4.0f, y + 2.0f, 1.5f, h - 4.0f);
    }

    void setZoomBar(bool on, bool report = true) {
        zoombar = on;
        if (!on) { sel_back.reset(); setZoom(0.0, 1.0, report); }  // without the scrollbar the whole buffer comes back
        if (transport && expanded_height < transportMinHeight()) expanded_height = transportMinHeight();
        if (expanded) sizeTo(static_cast<float>(width()), expanded_height);
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ Channel view and marks
    static constexpr float kStripW = 8.0f;          // channel strip at the left of the waveform
    static constexpr float kLaneBarW = 12.0f;       // channel scrollbar at the right, with its gap
    static constexpr float kNameMinLane = 10.0f;    // thinner lanes have no name
    static constexpr float kHdrIcon = 10.0f;
    enum HdrId { IconLanes, IconSelection };
    struct HdrIcon { HdrId id; float x; };

    bool windowed() const { return !all_lanes && lane_count < channels; }
    bool filtered() const { return sel_view && !sel_lanes.empty(); }
    bool laneBar() const { return channels > kLanesPerPage || windowed(); }

    // first channel and number of channels of the current window
    std::pair<int, int> laneWindow() const {
        if (!windowed()) return {0, channels};
        const int n = std::clamp(lane_count, 1, channels);
        return {std::clamp(lane_first, 0, channels - n), n};
    }

    std::vector<int> shownLanes() const {
        if (filtered()) return sel_lanes;
        const auto w = laneWindow();
        std::vector<int> v(static_cast<size_t>(w.second));
        for (int i = 0; i < w.second; ++i) v[static_cast<size_t>(i)] = w.first + i;
        return v;
    }

    // channel of the lane at height y (-1: outside the waveform)
    int laneAt(const Lay& L, float y) const {
        if (y < L.wy || y >= L.wy + L.wh) return -1;
        const std::vector<int> shown = shownLanes();
        const int row = static_cast<int>((y - L.wy) / L.wh * static_cast<float>(shown.size()));
        return shown[static_cast<size_t>(std::clamp(row, 0, static_cast<int>(shown.size()) - 1))];
    }

    // channel whose name is at the point (-1: none)
    int nameAt(const Lay& L, float x, float y) {
        const int c = channels > 1 ? laneAt(L, y) : -1;
        if (c < 0) return -1;
        const float laneH = L.wh / static_cast<float>(shownLanes().size());
        if (laneH < kNameMinLane || std::fmod(y - L.wy, laneH) > 12.0f) return -1;
        const float w = std::min(90.0f, textWidth(displayName(channelRealName(c)), 7.5f));
        return x >= L.wx && x <= L.wx + w + 8.0f ? c : -1;
    }

    // outlet: chview <first> <last>, counted from 0 (as the array names)
    void emitLanes() {
        const auto w = laneWindow();
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(w.first));
        SETFLOAT(&a[1], static_cast<t_float>(w.first + w.second - 1));
        outletAnything(ctrlOutletIdx(), gensym("chview"), 2, a);
    }

    void emitMarks() {
        Atoms a;
        for (int c : marks) a.f(static_cast<float>(c));
        outletAnything(ctrlOutletIdx(), gensym("mark"), static_cast<int>(a.v.size()), a.v.data());
    }

    void emitSelectionView() {
        t_atom a;
        SETFLOAT(&a, sel_view ? 1.0f : 0.0f);
        outletAnything(ctrlOutletIdx(), gensym("showselection"), 1, &a);
    }

    // Channel window chosen by the user (scrollbar, icon, property or message). It ends the channel
    // filter of the selection view, keeping the time view
    void setLanes(bool all, int first, int count, bool report = true) {
        const std::vector<int> before = shownLanes();
        const bool was_filtered = filtered();
        if (was_filtered) {
            sel_view = false;
            sel_lanes.clear();
            sel_back.reset();
            if (report) emitSelectionView();
        }
        all_lanes = all;
        if (!all) {
            lane_count = std::clamp(count, 1, channels);
            lane_first = std::clamp(first, 0, channels - lane_count);
        }
        if (!was_filtered && shownLanes() == before) return;
        if (report) emitLanes();
        repaint(gramsci::LAYER_ALL);
    }

    // true: every channel; false: back to the window (the first page if there was none)
    void showAllLanes(bool all, bool report = true) {
        const int count = lane_count < channels ? lane_count : std::min(kLanesPerPage, channels);
        setLanes(all, lane_first, count, report);
    }

    void setMarks(std::set<int> m, bool report = true) {
        if (m == marks) return;
        marks = std::move(m);
        if (report) emitMarks();
        repaint(gramsci::LAYER_ALL);
    }

    // Click: marks only this channel (or none, if it was the only one). Cmd/Ctrl: toggles it.
    // Shift: the range from the last clicked channel (added to the marks with Cmd/Ctrl)
    void clickName(int c, bool toggle, bool range) {
        std::set<int> m = marks;
        if (range && mark_anchor >= 0 && mark_anchor < channels) {
            if (!toggle) m.clear();
            for (int i = std::min(c, mark_anchor); i <= std::max(c, mark_anchor); ++i) m.insert(i);
        } else {
            if (toggle) {
                if (!m.erase(c)) m.insert(c);
            } else if (m.size() == 1 && m.count(c)) {
                m.clear();
            } else {
                m = {c};
            }
            mark_anchor = c;
        }
        setMarks(std::move(m));
    }

    // Selection view: only the marked channels, zoomed into the time selection. Leaving it brings the
    // previous channel and time views back
    void setSelectionView(bool on, bool report = true) {
        if (on == sel_view) return;
        if (on) {
            if (marks.empty() && !has_selection) {
                pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: nothing to show: mark channels or select a stretch");
                return;
            }
            sel_view = true;
            sel_lanes.assign(marks.begin(), marks.end());
            if (has_selection) {
                sel_back = TimeView{view_start, view_end, page_len, home_start};
                setZoom(sel_start, sel_end, report);
            }
        } else {
            sel_view = false;
            sel_lanes.clear();
            if (sel_back) {
                const bool moved = showRange(sel_back->start, sel_back->end);
                page_len = sel_back->len;
                home_start = sel_back->home;
                sel_back.reset();
                if (moved && report) emitZoom();
            }
        }
        if (report) emitSelectionView();
        repaint(gramsci::LAYER_ALL);
    }

    // another file or another number of channels: first page, no marks
    void resetLanes() {
        marks.clear();
        mark_anchor = -1;
        sel_view = false;
        sel_lanes.clear();
        sel_back.reset();
        all_lanes = false;
        lane_first = 0;
        lane_count = kLanesPerPage;
        drag_mode = DragMode::None;
    }

    std::vector<HdrIcon> headerIcons() const {
        std::vector<HdrIcon> v;
        float x = static_cast<float>(width()) - 39.0f;
        if (laneBar() || filtered()) { v.push_back({IconLanes, x}); x -= kHdrIcon + 5.0f; }
        if (sel_view || has_selection || !marks.empty()) v.push_back({IconSelection, x});
        return v;
    }

    void pressHeaderIcon(HdrId id) {
        if (id == IconSelection) {
            setSelectionView(!sel_view);
        } else if (filtered()) {
            setSelectionView(false);
            showAllLanes(true);
        } else {
            showAllLanes(windowed());
        }
    }

    // Thumb of the channel scrollbar, in pixels (never too short to grab)
    void laneThumb(const Lay& L, float& y0, float& y1) const {
        const auto w = laneWindow();
        const float step = L.wh / static_cast<float>(std::max(1, channels));
        y0 = L.wy + static_cast<float>(w.first) * step;
        y1 = y0 + static_cast<float>(w.second) * step;
        const float min_h = std::min(kThumbMin, L.wh);
        if (y1 - y0 < min_h) {
            const float c = std::clamp((y0 + y1) * 0.5f, L.wy + min_h * 0.5f, L.wy + L.wh - min_h * 0.5f);
            y0 = c - min_h * 0.5f;
            y1 = c + min_h * 0.5f;
        }
    }

    // Handles resize, the thumb moves, a click outside centers the window there, double click shows all
    void pressLaneBar(const Lay& L, float x, float y) {
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_bar_click_time).count();
        const bool double_click = elapsed_ms < 400 && std::hypot(x - last_bar_click_x, y - last_bar_click_y) < 10.0f;
        last_bar_click_time = now;
        last_bar_click_x = x;
        last_bar_click_y = y;
        if (double_click) { showAllLanes(true); return; }

        float y0, y1;
        laneThumb(L, y0, y1);
        const bool no_thumb = filtered();
        if (!no_thumb && y >= y0 - 3.0f && y <= y0 + 5.0f) drag_mode = DragMode::LaneStart;
        else if (!no_thumb && y >= y1 - 5.0f && y <= y1 + 3.0f) drag_mode = DragMode::LaneEnd;
        else {
            drag_mode = DragMode::LanePan;
            if (no_thumb || y < y0 || y > y1) {
                const int count = lane_count < channels ? lane_count : std::min(kLanesPerPage, channels);
                const int at = static_cast<int>((y - L.wy) / L.wh * static_cast<float>(channels));
                if (no_thumb || windowed()) setLanes(false, at - count / 2, count);
            }
        }
        const auto w = laneWindow();
        drag_anchor_y = y;
        drag_init_first = w.first;
        drag_init_count = w.second;
    }

    void dragLaneBar(const Lay& L, float y) {
        const int d = static_cast<int>(std::lround((y - drag_anchor_y) / L.wh * static_cast<float>(channels)));
        if (std::fabs(y - drag_anchor_y) > 2.0f) last_bar_click_time = {};
        const int first = drag_init_first, end = drag_init_first + drag_init_count;
        if (drag_mode == DragMode::LaneStart) {
            const int a = std::clamp(first + d, 0, end - 1);
            if (a != laneWindow().first) setLanes(false, a, end - a);
        } else if (drag_mode == DragMode::LaneEnd) {
            const int b = std::clamp(end + d, first + 1, channels);
            if (b - first != laneWindow().second) setLanes(false, first, b - first);
        } else if (drag_init_count < channels) {
            const int a = std::clamp(first + d, 0, channels - drag_init_count);
            if (a != laneWindow().first) setLanes(false, a, drag_init_count);
        }
    }

    void drawLaneBar(gramsci::Graphics& g, const Lay& L) {
        const float x = L.wx + L.ww + 4.0f, w = 8.0f;
        g.setColor(c_text.withAlpha(0.15f));
        g.fillRoundedRect(x, L.wy, w, L.wh, w * 0.5f);
        if (!filtered()) {
            float y0, y1;
            laneThumb(L, y0, y1);
            g.setColor(c_text.withAlpha(0.45f));
            g.fillRoundedRect(x, y0, w, y1 - y0, w * 0.5f);
            g.setColor(c_text);                               // handles
            g.fillRect(x + 2.0f, y0 + 2.5f, w - 4.0f, 1.5f);
            g.fillRect(x + 2.0f, y1 - 4.0f, w - 4.0f, 1.5f);
        }
        g.setColor(c_sel);                                    // where the marked channels are
        for (int c : marks) {
            const float my = L.wy + (static_cast<float>(c) + 0.5f) / static_cast<float>(channels) * L.wh;
            g.fillRect(x + 1.0f, my - 0.75f, w - 2.0f, 1.5f);
        }
    }

    // ------------------------------------------------------------------ Message Handling
    void onInlet(int idx, t_symbol*, int argc, t_atom* argv) {
        if (idx == KEYNAME || idx == LUAKEYS) {
            if (argc >= 2 && argv[0].a_type == A_FLOAT) {
                const bool down = (atom_getfloat(&argv[0]) != 0.0f);
                std::string name;
                if (argv[1].a_type == A_SYMBOL && argv[1].a_w.w_symbol) {
                    name = argv[1].a_w.w_symbol->s_name;
                } else if (argv[1].a_type == A_FLOAT) {
                    char b[32];
                    std::snprintf(b, sizeof(b), "%g", static_cast<double>(argv[1].a_w.w_float));
                    name = b;
                }
                if (name == "Shift_L" || name == "Shift_R" || name == "Shift") {
                    shift_down = down;
                } else if (name == "Control_L" || name == "Control_R" || name == "Control") {
                    ctrl_down = down;
                }
            }
        }
    }

    void onBang(int) {
        emitInfo();
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d = 0.0f) {
            return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d;
        };
        auto sym = [&](int i) {
            return (i < argc && argv[i].a_type == A_SYMBOL) ? std::string(argv[i].a_w.w_symbol->s_name) : std::string();
        };

        if (sel == "bang") {
            emitInfo();
        } else if (sel == "open" || sel == "read") {
            if (argc >= 1) {
                openFile(sym(0));
            } else {
                pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: 'open' requires a filename (e.g. open voice.wav)");
            }
        } else if (sel == "selection") {
            if (argc == 0 || (argc == 1 && num(0, 0.0f) == 0.0f)) {
                has_selection = false;
                sel_start = 0.0f;
                sel_end = 1.0f;
            } else if (argc >= 2) {
                sel_start = std::clamp(num(0, 0.0f), 0.0f, 1.0f);
                sel_end = std::clamp(num(1, 1.0f), 0.0f, 1.0f);
                if (sel_end < sel_start) std::swap(sel_start, sel_end);
                has_selection = (sel_end - sel_start) * static_cast<float>(buffer_size) >= 1.0f;
            }
            if (!restoringState()) emitSelection();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "selection_ms") {
            if (argc >= 2 && buffer_size > 0 && sr > 0.0f) {
                const float dur_ms = (static_cast<float>(buffer_size) / sr) * 1000.0f;
                if (dur_ms > 0.0f) {
                    sel_start = std::clamp(num(0, 0.0f) / dur_ms, 0.0f, 1.0f);
                    sel_end = std::clamp(num(1, dur_ms) / dur_ms, 0.0f, 1.0f);
                    if (sel_end < sel_start) std::swap(sel_start, sel_end);
                    has_selection = (sel_end - sel_start) * static_cast<float>(buffer_size) >= 1.0f;
                    emitSelection();
                    repaint(gramsci::LAYER_MAIN);
                }
            }
        } else if (sel == "zoom") {
            if (argc >= 2) setZoom(num(0, 0.0f), num(1, 1.0f));
            else setZoom(0.0, 1.0);
        } else if (sel == "zoom_ms") {
            if (argc >= 2 && buffer_size > 0 && sr > 0.0f) {
                const double dur_ms = static_cast<double>(buffer_size) / sr * 1000.0;
                setZoom(num(0, 0.0f) / dur_ms, num(1, 0.0f) / dur_ms);
            }
        } else if (sel == "zoombar") {
            setZoomBar(argc == 0 || num(0, 1.0f) != 0.0f);
        } else if (sel == "extheads") {
            ext_heads = (argc == 0 || num(0, 1.0f) != 0.0f);
            if (ext_heads && extActive()) startAnimClock();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "chview") {
            // chview <first> <last> (from 0), chview <first>, chview scroll, chview all (or no argument)
            if (argc == 0 || sym(0) == "all") showAllLanes(true);
            else if (sym(0) == "scroll") showAllLanes(false);
            else if (argv[0].a_type == A_FLOAT) {
                int a = static_cast<int>(num(0, 0.0f));
                int count = lane_count < channels ? lane_count : std::min(kLanesPerPage, channels);
                if (argc >= 2) {
                    int b = static_cast<int>(num(1, 0.0f));
                    if (b < a) std::swap(a, b);
                    a = std::clamp(a, 0, channels - 1);
                    count = std::clamp(b, 0, channels - 1) - a + 1;
                }
                setLanes(false, a, count);
            }
        } else if (sel == "mark") {
            std::set<int> m;
            for (int i = 0; i < argc; ++i) {
                const int c = static_cast<int>(num(i, -1.0f));
                if (c >= 0 && c < channels) m.insert(c);
            }
            mark_anchor = m.empty() ? -1 : *m.begin();
            setMarks(std::move(m));
        } else if (sel == "showselection") {
            setSelectionView(argc == 0 || num(0, 1.0f) != 0.0f);
        } else if (sel == "record" || sel == "rec") {
            if (!canRecord()) {
                pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: recording needs @enablerec, @receive~ or @catch~");
                return;
            }
            const bool start = (argc == 0 || num(0, 1.0f) != 0.0f);
            if (start) opened_file.clear();
            actRecord(start);
        } else if (sel == "mode" || sel == "poly") {
            if (sel == "poly") {
                poly_mode = (argc == 0 || num(0, 1.0f) != 0.0f);
            } else if (argc >= 1) {
                poly_mode = (sym(0) == "poly") || (sym(0).empty() && num(0, 0.0f) != 0.0f);
            }
            if (!poly_mode) poly_pool.stopAll();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "voice" || sel == "voice_ms") {
            if (!canPlay()) {
                pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: playback needs @enableplay, @mode poly, @send~ or @throw~");
                return;
            }
            if (argc < 1) return;
            const bool in_ms = (sel == "voice_ms");
            const auto vid = gramsci::poly::VoiceId::fromAtom(argv[0]);
            float s0 = has_selection ? sel_start : 0.0f;
            float s1 = has_selection ? sel_end   : 1.0f;
            float rate = play_speed.load(std::memory_order_relaxed);
            int envIdx = 1;
            if (argc >= 2 && argv[1].a_type == A_FLOAT && (argc < 3 || argv[2].a_type != A_FLOAT)) {
                rate = atom_getfloat(&argv[1]);
                envIdx = 2;
            } else if (argc >= 3 && argv[1].a_type == A_FLOAT && argv[2].a_type == A_FLOAT) {
                const float dur_ms = (sr > 0.0f) ? (static_cast<float>(buffer_size) / sr) * 1000.0f : 1.0f;
                s0 = in_ms ? (dur_ms > 0.0f ? atom_getfloat(&argv[1]) / dur_ms : 0.0f) : atom_getfloat(&argv[1]);
                s1 = in_ms ? (dur_ms > 0.0f ? atom_getfloat(&argv[2]) / dur_ms : 1.0f) : atom_getfloat(&argv[2]);
                if (argc >= 4 && argv[3].a_type == A_FLOAT) {
                    rate = atom_getfloat(&argv[3]);
                    envIdx = 4;
                } else {
                    envIdx = 3;
                }
            }
            int8_t inlineLoop = -1;
            const auto curve = gramsci::poly::parseCurve(default_easing);
            const auto env = gramsci::poly::parseEnvAtoms(argc, argv, envIdx, default_env, curve, &inlineLoop);
            poly_pool.trigger(vid, 0, static_cast<size_t>(std::max(1, buffer_size)),
                              s0, s1, rate, play_loop.load(std::memory_order_relaxed), 1.0f, env, inlineLoop);
            t_atom idAtom;
            vid.toAtom(idAtom);
            outletAnything(ctrlOutletIdx(), gensym("start"), 1, &idAtom);
            startAnimClock();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "play") {
            if (!canPlay()) {
                pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: playback needs @enableplay, @send~ or @throw~");
                return;
            }
            if (poly_mode && argc >= 3 && argv[1].a_type == A_FLOAT && argv[2].a_type == A_FLOAT) {
                onAnything(0, gensym("voice"), argc, argv);
                return;
            }
            const bool start = (argc == 0 || num(0, 1.0f) != 0.0f);
            actPlay(start);
        } else if (sel == "pause") {
            if (!canPlay()) return;
            if (argc >= 1 && (poly_mode || poly_pool.anyActive()) &&
                (argv[0].a_type == A_SYMBOL || argc >= 2)) {
                const auto vid = gramsci::poly::VoiceId::fromAtom(argv[0]);
                const bool p = (argc >= 2) ? (num(1, 1.0f) != 0.0f) : true;
                poly_pool.setVoicePaused(vid, p);
            } else if (argc == 0) {
                const bool next = !paused.load(std::memory_order_relaxed);
                paused.store(next, std::memory_order_release);
                poly_pool.setPausedAll(next);
            } else {
                const bool next = num(0, 1.0f) != 0.0f;
                paused.store(next, std::memory_order_release);
                poly_pool.setPausedAll(next);
            }
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "resume") {
            if (!canPlay()) return;
            if (argc >= 1) {
                poly_pool.setVoicePaused(gramsci::poly::VoiceId::fromAtom(argv[0]), false);
            } else {
                paused.store(false, std::memory_order_release);
                poly_pool.setPausedAll(false);
                if (!poly_mode) playing.store(true, std::memory_order_release);
            }
            startAnimClock();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "stop") {
            if (argc >= 1 && sym(0) != "all") {
                poly_pool.stopVoice(gramsci::poly::VoiceId::fromAtom(argv[0]));
                repaint(gramsci::LAYER_MAIN);
            } else {
                actStop();
            }
        } else if (sel == "loop" || sel == "vloop") {
            if (sel == "vloop" || argc >= 2 || (argc == 1 && argv[0].a_type == A_SYMBOL)) {
                if (argc >= 1) {
                    const auto vid = gramsci::poly::VoiceId::fromAtom(argv[0]);
                    const bool lp = (argc >= 2) ? (num(1, 0.0f) != 0.0f) : true;
                    bool respawned = false;
                    poly_pool.setVoiceLoop(vid, lp, static_cast<size_t>(std::max(1, buffer_size)), &respawned);
                    if (respawned) {
                        t_atom idAtom;
                        vid.toAtom(idAtom);
                        outletAnything(ctrlOutletIdx(), gensym("start"), 1, &idAtom);
                        startAnimClock();
                    }
                }
            } else if (argc == 0) {
                const bool next = !play_loop.load(std::memory_order_relaxed);
                play_loop.store(next, std::memory_order_release);
                poly_pool.setGlobalLoop(next);
            } else {
                const bool next = num(0, 1.0f) != 0.0f;
                play_loop.store(next, std::memory_order_release);
                poly_pool.setGlobalLoop(next);
            }
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "looprec") {
            if (!canRecord()) {
                pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: recording needs @enablerec, @receive~ or @catch~");
                return;
            }
            loop_rec.store(argc == 0 ? !loop_rec.load() : num(0, 1.0f) != 0.0f, std::memory_order_release);
        } else if (sel == "speed" || sel == "rate") {
            if (sel == "rate" && argc >= 2) {
                poly_pool.setVoiceRate(gramsci::poly::VoiceId::fromAtom(argv[0]), num(1, 1.0f));
            } else if (argc >= 2) {
                poly_pool.setVoiceRate(gramsci::poly::VoiceId::fromAtom(argv[0]), num(1, 1.0f));
            } else if (argc >= 1) {
                play_speed.store(num(0, 1.0f), std::memory_order_release);
            }
        } else if (sel == "gain") {
            if (argc >= 2) {
                poly_pool.setVoiceGain(gramsci::poly::VoiceId::fromAtom(argv[0]), std::max(0.0f, num(1, 1.0f)));
            }
        } else if (sel == "env" || sel == "envelope") {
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
        } else if (sel == "easing" || sel == "curve" || sel == "reasing") {
            default_easing = gramsci::atomsToText(argc, argv);
            if (default_easing.empty() || default_easing == "line") default_easing = "linear";
            refreshDefaultEnv();
        } else if (sel == "seek") {
            if (argc >= 1) {
                double target = static_cast<double>(num(0, 0.0f));
                setPlayPosJump(std::clamp(target, 0.0, static_cast<double>(buffer_size)));
                cursor_on = true;
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (sel == "seek_ms") {
            if (argc >= 1 && sr > 0.0f) {
                double target_ms = static_cast<double>(num(0, 0.0f));
                double target_smp = (target_ms / 1000.0) * static_cast<double>(sr);
                setPlayPosJump(std::clamp(target_smp, 0.0, static_cast<double>(buffer_size)));
                cursor_on = true;
                repaint(gramsci::LAYER_MAIN);
            }
        } else if (sel == "send~" || sel == "receive~" || sel == "throw~" || sel == "catch~") {
            std::string name;
            if (argc >= 1) {
                char buf[MAXPDSTRING];
                atom_string(&argv[0], buf, MAXPDSTRING);
                name = argv[0].a_type == A_SYMBOL ? argv[0].a_w.w_symbol->s_name : buf;
            }
            for (int k = 0; k < kNumBuses; ++k) if (sel == busClass(k)) setBus(k, name);
        } else if (sel == "transport") {
            transport = (argc == 0 || num(0, 1.0f) != 0.0f);
            if (!transport) { sel_back.reset(); setZoom(0.0, 1.0); }
            if (transport && expanded_height < transportMinHeight()) expanded_height = transportMinHeight();
            if (expanded) sizeTo(static_cast<float>(width()), expanded_height);
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "fps" || sel == "guifps") {
            if (argc >= 1) {
                fps = std::clamp(num(0, 30.0f), 1.0f, 120.0f);
                setGuiFps(fps);
            }
        } else if (sel == "expand") {
            expanded = (argc == 0 || num(0, 1.0f) != 0.0f);
            if (expanded) sizeTo(static_cast<float>(width()), expanded_height);
            else sizeTo(static_cast<float>(width()), compact_height);
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "collapse") {
            expanded = false;
            sizeTo(static_cast<float>(width()), compact_height);
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "view") {
            expanded = (argc == 0 || num(0, 1.0f) != 0.0f);
            if (expanded) sizeTo(static_cast<float>(width()), expanded_height);
            else sizeTo(static_cast<float>(width()), compact_height);
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "write") {
            writeFile(argc, argv);
        } else if (sel == "folder") {
            write_folder = (argc >= 1 && sym(0) == "-") ? "" : gramsci::atomsToText(argc, argv);
        } else if (sel == "overwrite") {
            write_overwrite = argc == 0 ? !write_overwrite : num(0, 1.0f) != 0.0f;
        } else if (sel == "bits") {
            write_fmt = (argc >= 1 && argv[0].a_type == A_FLOAT)
                ? gramsci::wavwrite::parseFormat(std::to_string(static_cast<int>(num(0, 24.0f))))
                : gramsci::wavwrite::parseFormat(gramsci::atomsToText(argc, argv));
        } else if (sel == "global") {
            global_name = argc == 0 ? !global_name : num(0, 1.0f) != 0.0f;
            channel_names.clear();
            resolveArrays(true);
            waveChanged();
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "prefix" || sel == "name") {
            if (argc >= 1) {
                prefix = sym(0);
                channel_names.clear();
                resolveArrays(true);
                waveChanged();
                repaint(gramsci::LAYER_ALL);
            }
        } else if (sel == "set") {
            if (argc >= 1) {
                if (channels != std::min(argc, kMaxChannels)) resetLanes();
                channels = std::min(argc, kMaxChannels);
                channel_names.clear();
                for (int i = 0; i < channels; ++i) {
                    channel_names.push_back(sym(i));
                }
                resolveArrays(false);
                checkChannels();
                waveChanged();
                repaint(gramsci::LAYER_ALL);
            }
        } else if (sel == "create") {
            if (argc >= 1) prefix = sym(0);
            if (argc >= 2) {
                const int n = std::clamp(static_cast<int>(num(1, 1.0f)), 1, kMaxChannels);
                if (n != channels) resetLanes();
                channels = n;
            }
            if (argc >= 3) buffer_size = std::max(1, static_cast<int>(num(2, 48000.0f)));
            file_sr = 0.0f;
            resolveArrays(true);
            checkChannels();
            waveChanged();
            repaint(gramsci::LAYER_ALL);
        } else if (sel == "resize") {
            resizeFrames(static_cast<long>(num(0, static_cast<float>(buffer_size))));
        } else if (sel == "sizems" || sel == "sizes") {
            const double t = num(0, 0.0f) * (sel == "sizems" ? 0.001 : 1.0);
            if (t > 0.0) resizeFrames(framesFor(t, sys_getsr() > 0.0f ? sys_getsr() : sr));
            else pd_error(reinterpret_cast<t_object*>(this), "gr.buf~: %s needs a length above 0", sel.c_str());
        } else if (sel == "clear") {
            opened_file.clear();
            file_sr = 0.0f;
            for (auto* ga : arrays) {
                if (!ga) continue;
                int sz = 0;
                t_word* vec = nullptr;
                if (garray_getfloatwords(ga, &sz, &vec) && vec && sz > 0) {
                    for (int i = 0; i < sz; ++i) vec[i].w_float = 0.0f;
                    garray_redraw(ga);
                }
            }
            waveChanged();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "redraw") {
            resolveArrays(false);
            for (auto* ga : arrays) if (ga) garray_redraw(ga);
            waveChanged();
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "size" || sel == "getsize") {
            t_atom a;
            SETFLOAT(&a, static_cast<t_float>(buffer_size));
            outletAnything(ctrlOutletIdx(), gensym("size"), 1, &a);
        } else if (sel == "channels" || sel == "getchannels") {
            t_atom a;
            SETFLOAT(&a, static_cast<t_float>(channels));
            outletAnything(ctrlOutletIdx(), gensym("channels"), 1, &a);
        } else if (sel == "duration" || sel == "getduration") {
            const float esr = effectiveSrcSr();
            const float dur_ms = esr > 0.0f ? (static_cast<float>(buffer_size) / esr) * 1000.0f : 0.0f;
            t_atom a;
            SETFLOAT(&a, dur_ms);
            outletAnything(ctrlOutletIdx(), gensym("duration"), 1, &a);
        } else if (sel == "sr") {
            if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                const float v = std::max(0.0f, atom_getfloat(&argv[0]));
                file_sr = v;
                if (node_) node_->sr.store(v > 0.0f ? v : sr, std::memory_order_relaxed);
                repaint(gramsci::LAYER_MAIN);
            } else {
                t_atom a;
                SETFLOAT(&a, effectiveSrcSr());
                outletAnything(ctrlOutletIdx(), gensym("sr"), 1, &a);
            }
        } else if (sel == "srcomp") {
            sr_comp.store(argc == 0 ? !sr_comp.load() : (num(0, 1.0f) != 0.0f));
        } else if (sel == "resample") {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL) {
                const std::string rm = argv[0].a_w.w_symbol->s_name;
                resample_mode = (rm == "load") ? ResampleLoad : (rm == "auto") ? ResampleAuto : ResampleOff;
            } else if (argc >= 1 && argv[0].a_type == A_FLOAT) {
                const float v = atom_getfloat(&argv[0]);
                if (v >= 8000.0f) startResampleJob(v);
                else resample_mode = std::clamp(static_cast<int>(v), 0, 2);
            } else {
                startResampleJob(sr);
            }
        } else if (sel == "adm") {
            emitAdm();
        } else if (sel == "adm_clear") {
            adm_scene.clear();
        } else if (sel == "adm_hoa") {
            const int ord = argc >= 1 ? std::clamp(static_cast<int>(num(0, 1.0f)), 0, 8) : 1;
            adm_scene.clear();
            adm_scene.primary_kind = gramsci::adm::Kind::HOA;
            adm_scene.hoa_order = ord;
        } else if (sel == "adm_obj") {
            if (argc >= 4) {
                const int ch = std::max(0, static_cast<int>(num(0, 0.0f)));
                const float az = num(1, 0.0f);
                const float el = num(2, 0.0f);
                const float dist = argc >= 4 ? num(3, 1.0f) : 1.0f;
                const std::string nm = argc >= 5 ? sym(4) : ("Obj" + std::to_string(ch));
                adm_scene.primary_kind = gramsci::adm::Kind::Objects;
                adm_scene.hoa_order = -1;
                bool found = false;
                for (auto& t : adm_scene.tracks) {
                    if (t.channel == ch) {
                        t.kind = gramsci::adm::Kind::Objects;
                        t.az = az; t.el = el; t.dist = dist;
                        if (!nm.empty()) t.name = nm;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    gramsci::adm::Track tr;
                    tr.channel = ch;
                    tr.kind = gramsci::adm::Kind::Objects;
                    tr.az = az; tr.el = el; tr.dist = dist; tr.name = nm;
                    adm_scene.tracks.push_back(std::move(tr));
                }
            }
        } else if (sel == "info") {
            emitInfo();
        }
    }

    // ------------------------------------------------------------- properties
    // Fields that touch Pd arrays (prefix, channels, size) are message only
    // (prefix/create/resize): they are not safe outside the Pd thread.
    // ------------------------------------------------------------------ saved with the patch

    // the file, not the contents of the arrays
    void saveState(StateWriter& w) {
        if (!opened_file.empty()) w.msg("open", Atoms().s(opened_file));
        if (has_selection) w.msg("selection", {sel_start, sel_end});
        // the window chosen by the user, not the one reached while playing or in the selection view
        const double len = sel_back ? sel_back->len : page_len;
        if (len < 1.0 - 1e-9) {
            const double a = std::min(sel_back ? sel_back->home : home_start, 1.0 - len);
            w.msg("zoom", {static_cast<float>(a), static_cast<float>(a + len)});
        }
        if (windowed()) {
            const auto v = laneWindow();
            if (v.first != 0 || v.second != kLanesPerPage)
                w.msg("chview", {static_cast<float>(v.first), static_cast<float>(v.first + v.second - 1)});
        } else if (channels > kLanesPerPage) {
            w.msg("chview", Atoms().s("all"));
        }
        if (!marks.empty()) {
            Atoms a;
            for (int c : marks) a.f(static_cast<float>(c));
            w.msg("mark", a);
        }
    }
    void restoreState(const char* s, int argc, t_atom* argv) {
        // a file that cannot be found now stays saved
        if (std::string(s) == "open" && argc >= 1 && argv[0].a_type == A_SYMBOL) opened_file = atom_getsymbol(argv)->s_name;
        onAnything(0, gensym(s), argc, argv);
    }
    // presets: the file and the selection; the zoom is a view and stays
    void savePreset(StateWriter& w) {
        if (!opened_file.empty()) w.msg("open", Atoms().s(opened_file));
        if (has_selection) w.msg("selection", {sel_start, sel_end});
        else w.msg("selection");
    }
    void applyPreset(const char* s, int argc, t_atom* argv) {
        // the file that is already loaded is not read again
        if (std::string(s) == "open" && argc >= 1 && gramsci::atomsToText(1, argv) == opened_file) return;
        onAnything(0, gensym(s), argc, argv);
    }
    void presetOutput() { emitSelection(); }

    std::string propertyArgName(const std::string& m) const {
        if (m == "set_fps") return "guifps";
        if (m == "set_expheight" || m == "set_allchannels" || m == "set_send" ||
            m == "set_receive" || m == "set_throw" || m == "set_catch") return "";
        return m.rfind("set_", 0) == 0 ? m.substr(4) : m;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Recording");
        b.addBool("Circular rec (looprec)", "set_looprec", loop_rec.load());

        b.section("Playback");
        b.addCombo("Mode", "set_mode", poly_mode ? 1 : 0, {"mono", "poly"});
        b.addBool("Loop", "set_loop", play_loop.load());
        b.addFloat("Speed", "set_speed", play_speed.load(), -16.0f, 16.0f);
        b.addBool("SR compensation (@srcomp)", "set_srcomp", sr_comp.load());
        b.addText("Envelope", "set_env", default_env_text.c_str());
        b.addText("Easing", "set_easing", default_easing.c_str());

        b.section("View");
        b.addBool("Expanded", "set_expanded", expanded);
        b.addInt("Expanded height", "set_expheight", static_cast<int>(expanded_height), 40, 2000);
        b.addFloat("GUI fps", "set_fps", fps, 1.0f, 120.0f);
        b.addFloat("Font size", "set_fontsize", fontsize, 6.0f, 32.0f);
        b.addBool("Transport bar", "set_transport", transport);
        b.addBool("Zoom scrollbar (in the transport bar)", "set_zoombar", zoombar);
        b.addBool("External play/rec rulers", "set_extheads", ext_heads);
        if (channels > kLanesPerPage) b.addBool("All channels at once", "set_allchannels", !windowed());

        b.section("Colors");
        themeProperty(b);
        b.addBool("Dark theme", "set_dark", dark_theme);
        b.addColor("Background", "set_bgcolor", c_bg.toHex().c_str());
        b.addColor("Waveform", "set_wavecolor", c_wave.toHex().c_str());
        b.addColor("Text", "set_textcolor", c_text.toHex().c_str());
        b.addColor("Selection", "set_selcolor", c_sel.toHex().c_str());
        b.addColor("Playhead", "set_headcolor", c_head.toHex().c_str());
        b.addColor("Rechead", "set_recheadcolor", c_rechead.toHex().c_str());

        b.section("Audio files (message write)");
        b.addFloat("Source sample rate (Hz)", "set_srcsr", effectiveSrcSr(), 0.0f, 384000.0f);
        b.addCombo("Resample mode", "set_resample", resample_mode, {"off", "load", "auto"});
        b.addText("Folder (empty = patch folder)", "set_folder", write_folder.c_str());
        b.addCombo("Bits", "set_bits", write_fmt == gramsci::wavwrite::Format::Pcm16 ? 0
                   : write_fmt == gramsci::wavwrite::Format::Pcm24 ? 1 : 2, {"16", "24", "32f"});
        b.addBool("Overwrite (otherwise -1, -2...)", "set_overwrite", write_overwrite);

        // Changing a bus creates Pd objects and rebuilds DSP: only safe on the Pd thread (the 0.9.3 native
        // panel runs on the interface thread; the Vanilla dialog and the 0.9.4+ Inspector send messages)
        if (!isPlugDataBackend() || gramsci::isPlugDataLuaHost()) {
            b.section("Audio buses (empty = off)");
            b.addText("Send to", "set_send", bus_name[BusSend].c_str());
            b.addText("Receive from", "set_receive", bus_name[BusReceive].c_str());
            b.addText("Throw to", "set_throw", bus_name[BusThrow].c_str());
            b.addText("Catch from", "set_catch", bus_name[BusCatch].c_str());
        }
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        const std::string m = method;
        gramsci::StateLock lk(stateMutex());
        static const char* const bus_methods[kNumBuses] = {"set_send", "set_receive", "set_throw", "set_catch"};
        for (int k = 0; k < kNumBuses; ++k) {
            if (m != bus_methods[k]) continue;
            std::string name;
            if (argc >= 1 && argv[0].a_type == A_SYMBOL) name = argv[0].a_w.w_symbol->s_name;
            setBus(k, name);
            return;
        }
        if (m == "set_folder") { write_folder = gramsci::atomsToText(argc, argv); return; }
        if (m == "set_srcsr") {
            const float v = argc >= 1 ? std::max(0.0f, atom_getfloat(&argv[0])) : 0.0f;
            file_sr = v;
            if (node_) node_->sr.store(v > 0.0f ? v : sr, std::memory_order_relaxed);
            return;
        }
        if (m == "set_resample") {
            const int i = argc >= 1 ? std::clamp(static_cast<int>(atom_getfloat(&argv[0])), 0, 2) : 0;
            resample_mode = i;
            return;
        }
        if (m == "set_srcomp") { sr_comp.store(argc >= 1 && atom_getfloat(&argv[0]) != 0.0f); return; }
        if (m == "set_bits") {
            const int i = argc >= 1 ? static_cast<int>(atom_getfloat(&argv[0])) : 1;
            write_fmt = i <= 0 ? gramsci::wavwrite::Format::Pcm16 : i == 1 ? gramsci::wavwrite::Format::Pcm24
                                                                           : gramsci::wavwrite::Format::Float32;
            return;
        }
        if (m == "set_overwrite") { write_overwrite = argc >= 1 && atom_getfloat(&argv[0]) != 0.0f; return; }
        if (m == "set_env") {
            default_env_text = gramsci::atomsToText(argc, argv);
            if (default_env_text.empty()) default_env_text = "gate";
            refreshDefaultEnv();
            return;
        }
        if (m == "set_easing") {
            default_easing = gramsci::atomsToText(argc, argv);
            if (default_easing.empty() || default_easing == "line") default_easing = "linear";
            refreshDefaultEnv();
            return;
        }
        if (argc < 1) return;
        auto hex = [&](gramsci::Color& c) {
            if (argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol) c = gramsci::Color::fromHex(argv[0].a_w.w_symbol->s_name);
        };
        const float v = atom_getfloat(&argv[0]);
        // the 0.9.3 native panel runs on the interface thread: no outlet messages from there
        const bool report = !isPlugDataBackend() || gramsci::isPlugDataLuaHost();
        if (m == "set_looprec") loop_rec.store(v != 0.0f, std::memory_order_release);
        else if (m == "set_mode") {
            poly_mode = (v != 0.0f);
            if (!poly_mode) poly_pool.stopAll();
        }
        else if (m == "set_loop") {
            const bool next = (v != 0.0f);
            play_loop.store(next, std::memory_order_release);
            poly_pool.setGlobalLoop(next);
        }
        else if (m == "set_speed") play_speed.store(v, std::memory_order_release);
        else if (m == "set_expanded") {
            expanded = v != 0.0f;
            sizeTo(static_cast<float>(width()), expanded ? expanded_height : compact_height);
        } else if (m == "set_expheight") {
            expanded_height = std::max(40.0f, v);
            if (expanded) sizeTo(static_cast<float>(width()), expanded_height);
        } else if (m == "set_fps") { fps = std::clamp(v, 1.0f, 120.0f); setGuiFps(fps); }
        else if (m == "set_fontsize") fontsize = std::clamp(v, 6.0f, 32.0f);
        else if (m == "set_dark") { dark_theme = v != 0.0f; clearThemeName(); applyTheme(dark_theme); }
        else if (m == "set_bgcolor") hex(c_bg);
        else if (m == "set_wavecolor") hex(c_wave);
        else if (m == "set_textcolor") { hex(c_text); c_bar_ink.reset(); }
        else if (m == "set_selcolor") hex(c_sel);
        else if (m == "set_headcolor") { hex(c_head); c_play_cursor.reset(); }
        else if (m == "set_recheadcolor") { hex(c_rechead); c_rec_cursor.reset(); }
        else if (m == "set_transport") {
            transport = v != 0.0f;
            if (!transport) { sel_back.reset(); setZoom(0.0, 1.0, report); }
            if (transport && expanded_height < transportMinHeight()) expanded_height = transportMinHeight();
            if (expanded) sizeTo(static_cast<float>(width()), expanded_height);
        } else if (m == "set_zoombar") setZoomBar(v != 0.0f, report);
        else if (m == "set_extheads") {
            ext_heads = v != 0.0f;
            if (ext_heads && extActive()) startAnimClock();
        }
        else if (m == "set_allchannels" && (v != 0.0f) == windowed()) showAllLanes(v != 0.0f, report);
    }

private:
    // The object's own palettes (@dark / @light)
    void applyTheme(bool dark) {
        using gramsci::Color;
        c_bar = Color(0, 0, 0, 255);
        c_bar_ink.reset();
        c_play_cursor.reset();
        c_rec_cursor.reset();
        if (dark) {
            c_bg = Color(30, 34, 44, 255);
            c_border = Color(55, 62, 78, 255);
            c_wave = Color(111, 143, 224, 255);
            c_text = Color(150, 160, 180, 255);
            c_grid = Color(48, 55, 70, 180);
            c_header = Color(24, 27, 35, 255);
            c_rec = Color(230, 60, 70, 255);
            c_play = Color(60, 195, 120, 255);
            c_pause = Color(225, 175, 45, 255);
            c_sel = Color(245, 195, 60, 255);
            c_head = c_play;      // playback ruler: green
            c_rechead = c_rec;    // record ruler: red
        } else {
            c_bg = Color(240, 242, 246, 255);
            c_border = Color(195, 200, 210, 255);
            c_wave = Color(60, 95, 190, 255);
            c_text = Color(80, 90, 110, 255);
            c_grid = Color(220, 225, 235, 180);
            c_header = Color(228, 231, 238, 255);
            c_rec = Color(210, 50, 60, 255);
            c_play = Color(40, 165, 90, 255);
            c_pause = Color(215, 155, 30, 255);
            c_sel = Color(230, 160, 30, 255);
            c_head = c_play;      // playback ruler: green
            c_rechead = c_rec;    // record ruler: red
        }
    }

    void emitAdm() {
        if (adm_scene.empty()) {
            t_atom a[2];
            SETFLOAT(&a[0], 0);
            SETSYMBOL(&a[1], gensym("none"));
            outletAnything(ctrlOutletIdx(), gensym("adm"), 2, a);
            return;
        }
        const int ntr = adm_scene.hoa_order >= 0
            ? (adm_scene.hoa_order + 1) * (adm_scene.hoa_order + 1)
            : static_cast<int>(adm_scene.tracks.size());
        t_atom ha[2];
        SETFLOAT(&ha[0], static_cast<t_float>(ntr));
        SETSYMBOL(&ha[1], gensym(gramsci::adm::kindName(adm_scene.primary_kind)));
        outletAnything(ctrlOutletIdx(), gensym("adm"), 2, ha);
        if (adm_scene.hoa_order >= 0) {
            t_atom aa[3];
            SETFLOAT(&aa[0], static_cast<t_float>(adm_scene.hoa_order));
            SETSYMBOL(&aa[1], gensym("acn"));
            SETSYMBOL(&aa[2], gensym("sn3d"));
            outletAnything(ctrlOutletIdx(), gensym("ambix"), 3, aa);
        }
        for (const auto& tr : adm_scene.tracks) {
            t_atom ta[6];
            SETFLOAT(&ta[0], static_cast<t_float>(tr.channel));
            SETSYMBOL(&ta[1], gensym(gramsci::adm::kindName(tr.kind)));
            SETFLOAT(&ta[2], tr.az);
            SETFLOAT(&ta[3], tr.el);
            SETFLOAT(&ta[4], tr.dist);
            SETSYMBOL(&ta[5], gensym(tr.name.empty() ? "-" : tr.name.c_str()));
            outletAnything(ctrlOutletIdx(), gensym("adm_track"), 6, ta);
        }
    }

    void emitInfo() {
        const float esr = effectiveSrcSr();
        const float dur_ms = esr > 0.0f ? (static_cast<float>(buffer_size) / esr) * 1000.0f : 0.0f;
        t_atom a[4];
        SETSYMBOL(&a[0], gensym(realPrefix().c_str()));
        SETFLOAT(&a[1], static_cast<t_float>(channels));
        SETFLOAT(&a[2], static_cast<t_float>(buffer_size));
        SETFLOAT(&a[3], dur_ms);
        outletList(ctrlOutletIdx(), 4, a);
        t_atom sa;
        SETFLOAT(&sa, esr);
        outletAnything(ctrlOutletIdx(), gensym("sr"), 1, &sa);
        if (!adm_scene.empty()) emitAdm();
    }
};

extern "C" void setup_gr0x2ebuf_tilde(void) {
    GrBuf::registerClass("gr.buf~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2ebuffer0x7e(void) {
    setup_gr0x2ebuf_tilde();
}
