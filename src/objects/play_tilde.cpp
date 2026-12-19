/**
 * @file play_tilde.cpp
 * @brief gr.play~ - plays a named buffer (a gr.buf~ or Pd arrays) on a multichannel signal outlet.
 *
 * Several gr.play~ can read the same buffer at once, each with its own position, speed, loop and range.
 * The buffer is found by name (see gr_buffer.h): `gr.play~ voice` or `gr.play~ @buf voice` plays the
 * gr.buf~ called voice in the same patch, or the Pd array(s) voice / voice-0 voice-1 ...
 *
 * Inlet 0 (signal, unused) and messages: play [0|1], pause [0|1], resume, stop, bang (restart), float
 *   (0 = stop, other = play), loop 0|1, speed f (negative = backwards), gain f, fade ms, seek <samples>,
 *   seek_ms <ms>, seek_norm <0..1>, selection <a> <b> (normalized range; no arguments = whole buffer),
 *   selection_ms <a> <b>, buf <name>, channels N (0 = same as the buffer), rebind, info, posrate Hz,
 *   fps, theme <name>, colors (bgcolor, iconcolor, playcolor, pausecolor, poscolor), properties.
 * Outlet 0: multichannel signal. Outlet 1: done | bound <name> <channels> <frames> | unbound <name> |
 *   pos <norm> <ms> | info <name> <channels> <frames> <ms>.
 */

#include "gramsci.hpp"
#include "gr_transport.h"
#include "gr_buffer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>

class GrPlay : public gramsci::Object<GrPlay> {
public:
    static constexpr float kDefaultHeight = 56.0f;
    static constexpr float kMinWaveHeight = 32.0f;
    struct Rect { float x = 0, y = 0, w = 0, h = 0; };

    // transport (any thread)
    std::atomic<bool> playing{false}, paused{false}, loop{false};
    std::atomic<bool> stop_req{false}, notify_done{false}, seek_pending{false}, scrubbing{false};
    std::atomic<double> pos{0.0}, seek_to{0.0}, scrub_target{0.0};
    std::atomic<float> speed{1.0f}, gain{1.0f}, fade_ms{5.0f};
    std::atomic<bool> sr_comp{true};
    std::atomic<float> array_sr{0.0f};
    std::atomic<float> range_a{0.0f}, range_b{1.0f};
    std::atomic<int> frames_seen{0};

    gramsci::buffer::Link link_;
    std::string pending_name_;               // name typed by the user, applied by the Pd thread
    bool name_dirty_ = false;
    int forced_channels = 0;                 // 0: as many as the buffer
    int out_ch_ = 1;                         // channels the DSP chain was built for
    t_sample* out_vec_ = nullptr;
    float sr_ = 48000.0f;
    double gain_env_ = 0.0;                  // fade state (audio thread)
    double dsp_pos_ = 0.0;
    double scrub_s1_ = 0.0, scrub_env_ = 0.0;
    double xfade_p_ = 0.0, xfade_ = 0.0, xfade_step_ = 0.0;
    bool was_scrub_ = false;

    float posrate = 0.0f;                    // Hz of "pos" messages (0: off)
    double last_pos_out_ = 0.0;
    bool show_name = true;
    bool bound_reported_ = false, was_bound_ = false;
    std::string reported_key_;
    int reported_ch_ = -1;

    std::optional<gramsci::theme::Theme> themed;
    std::optional<gramsci::Color> u_bg, u_icon, u_play, u_pause, u_pos, u_wave;
    gramsci::buffer::MiniWave mini_;

    t_clock* clock_ = nullptr;

    ~GrPlay() {
        if (clock_) clock_free(clock_);
        link_.release(this);
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        link_.zero = dollarZero();
        pending_name_ = p.getString("buf buffer name", p.getPositionalString(0, ""));
        forced_channels = std::clamp(static_cast<int>(p.getFloat("channels ch", 0.0f)), 0, gramsci::buffer::kMaxChannels);
        loop.store(p.getBool("loop", false));
        speed.store(p.getFloat("speed", 1.0f));
        sr_comp.store(p.getBool("srcomp", true));
        const float asr = std::max(0.0f, p.getFloat("sr", 0.0f));
        array_sr.store(asr);
        link_.array_sr = asr;
        gain.store(p.getFloat("gain", 1.0f));
        fade_ms.store(std::max(0.0f, p.getFloat("fade", 5.0f)));
        const float a0 = std::clamp(p.getFloat("start", 0.0f), 0.0f, 1.0f);
        const float b0 = std::clamp(p.getFloat("end", 1.0f), 0.0f, 1.0f);
        range_a.store(std::min(a0, b0));
        range_b.store(std::max(a0, b0));
        posrate = std::max(0.0f, p.getFloat("posrate", 0.0f));
        show_name = p.getBool("showname", true);
        setGuiFps(std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f));
        useTheme(p);
        optionalColorArg(p, "bgcolor bg", u_bg);
        optionalColorArg(p, "iconcolor", u_icon);
        optionalColorArg(p, "playcolor", u_play);
        optionalColorArg(p, "pausecolor", u_pause);
        optionalColorArg(p, "poscolor", u_pos);
        optionalColorArg(p, "wavecolor", u_wave);

        expanded = !p.getBool("collapsed", false);
        const float w = p.getFloat("width w", 240.0f);
        const float h = p.getFloat("height h", kDefaultHeight + kHeaderH);
        expanded_h = static_cast<int>(std::max(h, kDefaultHeight + kHeaderH));
        hdr.siginlets = 1;
        hdr.inlets = 1;
        createDspOutlets(1, 1);
        if (this->hasGui()) {
            setResizable(true, 80, static_cast<int>(kHeaderH), false);
            setSize(w, expanded ? h : kHeaderH);
        }

        link_.name = pending_name_;
        link_.rebind(this);
        refreshWave(true);
        clock_ = clock_new(this, reinterpret_cast<t_method>(&GrPlay::onTick));
        clock_delay(clock_, 100.0);
    }

    gramsci::Color waveColor() const {
        return u_wave.value_or(themed ? themed->wave : gramsci::Color(111, 143, 224, 255));
    }
    gramsci::Color wellColor() const {
        if (u_bg) {
            const float luma = 0.299f * u_bg->r + 0.587f * u_bg->g + 0.114f * u_bg->b;
            return gramsci::Color::lerp(*u_bg, luma < 128.0f ? gramsci::Color(0, 0, 0) : gramsci::Color(255, 255, 255), 0.28f);
        }
        return themed ? themed->well : gramsci::Color(20, 23, 30, 255);
    }
    gramsci::Color borderColor() const {
        return themed ? themed->border : gramsci::Color(55, 62, 78, 255);
    }
    gramsci::Color gridColor() const {
        return themed ? themed->grid : gramsci::Color(48, 55, 70, 160);
    }
    gramsci::Color nameColor() const {
        return u_icon.value_or(themed ? themed->text : gramsci::Color(220, 226, 240, 255));
    }

    bool refreshWave(bool force = false) {
        auto b = link_.get();
        frames_seen.store((b && b->ok()) ? b->frames() : 0, std::memory_order_relaxed);
        const int cols = std::clamp(static_cast<int>(std::round(width() - 10.0f)), 16, 1024);
        return mini_.refresh(b.get(), cols, force);
    }

    void onResized(int, int h) {
        if (expanded && h > static_cast<int>(kHeaderH) + 8) expanded_h = h;
        if (expanded) refreshWave(false);
        repaint(gramsci::LAYER_MAIN);
    }

    void optionalColorArg(const gramsci::ArgParser& p, const char* names, std::optional<gramsci::Color>& dst) {
        if (p.has(names)) dst = colorArg(p, names, gramsci::Color(0, 0, 0, 255));
    }

    std::string dollarZero() {
        t_glist* cnv = canvas();
        if (!cnv) cnv = canvas_getcurrent();
        if (!cnv) return "0";
        t_symbol* z = canvas_realizedollar(cnv, gensym("$0"));
        return (z && z->s_name) ? z->s_name : "0";
    }

    void onTheme(const gramsci::theme::Theme& t) { themed = t; }

    gramsci::transport::Look look() const {
        gramsci::transport::Look k = themed ? gramsci::transport::lookFrom(*themed) : gramsci::transport::Look();
        k.bar = u_bg.value_or(k.bar);
        k.icon = u_icon.value_or(k.icon);
        k.play = u_play.value_or(k.play);
        k.pause = u_pause.value_or(k.pause);
        k.head = u_pos.value_or(k.head);
        return k;
    }

    // ------------------------------------------------------------------ Pd thread: binding and events
    void emitBinding() {
        auto b = link_.get();
        const bool ok = b && b->ok();
        const std::string key = ok ? b->key : std::string();
        const int ch = ok ? b->channels() : 0;
        if (key == reported_key_ && ch == reported_ch_ && bound_reported_) return;
        bound_reported_ = true;
        reported_key_ = key;
        reported_ch_ = ch;
        if (ok) {
            t_atom a[3];
            SETSYMBOL(&a[0], gensym(link_.name.c_str()));
            SETFLOAT(&a[1], static_cast<t_float>(ch));
            SETFLOAT(&a[2], static_cast<t_float>(b->frames()));
            outletAnything(1, gensym("bound"), 3, a);
        } else if (!link_.name.empty()) {
            t_atom a;
            SETSYMBOL(&a, gensym(link_.name.c_str()));
            outletAnything(1, gensym("unbound"), 1, &a);
        }
    }

    // channel count changed with automatic channels: the DSP chain has to be built again
    void checkChannels() {
        if (forced_channels > 0) return;
        auto b = link_.get();
        const int want = std::max(1, b ? b->channels() : 1);
        if (want == out_ch_) return;
        const int state = canvas_suspend_dsp();
        canvas_resume_dsp(state);
    }

    static void onTick(GrPlay* self) {
        {
            gramsci::StateLock lk(self->stateMutex());
            self->tick();
        }
        const bool busy = self->playing.load() || self->scrubbing.load();
        clock_delay(self->clock_, busy ? 1000.0 / static_cast<double>(self->guiFps()) : 100.0);
    }

    int poll_div_ = 0;
    void tick() {
        const bool changed_name = name_dirty_;
        if (name_dirty_) {
            name_dirty_ = false;
            link_.name = pending_name_;
        }
        const bool busy = playing.load() || scrubbing.load();
        ++poll_div_;
        if (changed_name || poll_div_ >= (busy ? 3 : 1)) {
            poll_div_ = 0;
            const bool moved = changed_name ? link_.rebind(this) : link_.poll(this);
            const bool wave_changed = refreshWave(false);
            if (moved || changed_name) {
                emitBinding();
                checkChannels();
                repaint(gramsci::LAYER_ALL);
            } else if (wave_changed) {
                repaint(gramsci::LAYER_MAIN);
            }
        }
        if (notify_done.exchange(false)) {
            outletAnything(1, gensym("done"), 0, nullptr);
            repaint(gramsci::LAYER_MAIN);
        }
        if (busy || was_playing_) {
            if (posrate > 0.0f && busy) {
                const double now = clock_getlogicaltime();
                if (clock_gettimesince(last_pos_out_) >= 1000.0 / static_cast<double>(posrate)) {
                    last_pos_out_ = now;
                    emitPos();
                }
            }
            repaint(gramsci::LAYER_MAIN);
        }
        was_playing_ = busy;
    }
    bool was_playing_ = false;

    void emitPos() {
        const int fr = std::max(1, frames_seen.load());
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<t_float>(pos.load() / fr));
        SETFLOAT(&a[1], static_cast<t_float>(pos.load() / sr_ * 1000.0));
        outletAnything(1, gensym("pos"), 2, a);
    }

    // ------------------------------------------------------------------ DSP
    void dspSetup(t_signal** sp) {
        sr_ = sys_getsr() > 0.0f ? static_cast<float>(sys_getsr()) : 48000.0f;
        dsp_pos_ = pos.load(std::memory_order_relaxed);
        scrub_s1_ = dsp_pos_;
        xfade_ = 0.0;
        link_.rebind(this);
        auto b = link_.get();
        out_ch_ = forced_channels > 0 ? forced_channels : std::max(1, b ? b->channels() : 1);
        out_ch_ = std::min(out_ch_, gramsci::buffer::kMaxChannels);
        signal_setmultiout(&sp[1], out_ch_);
        out_vec_ = sp[1]->s_vec;
        dsp_add(&GrPlay::performCallback, 2, this, static_cast<t_int>(sp[0]->s_n));
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPlay*>(w[1])->perform(static_cast<int>(w[2]));
        return w + 3;
    }

    void perform(int n) {
        using namespace gramsci::buffer;
        t_sample* out = out_vec_;
        if (!out) return;
        std::fill(out, out + static_cast<size_t>(out_ch_) * static_cast<size_t>(n), 0.0f);
        auto b = link_.get();
        if (!b) return;
        Chan ch[kMaxChannels];
        const int nb = std::min(b->channels(), kMaxChannels);
        int frames = -1;
        for (int c = 0; c < nb; ++c) {
            ch[c] = chanOf(b->ga[static_cast<size_t>(c)]);
            if (ch[c].v) frames = frames < 0 ? ch[c].n : std::min(frames, ch[c].n);
        }
        if (frames < 2) { frames_seen.store(0, std::memory_order_relaxed); return; }
        frames_seen.store(frames, std::memory_order_relaxed);

        const bool scrub = scrubbing.load(std::memory_order_acquire);
        const float spd = speed.load(std::memory_order_relaxed);
        const double sr_ratio = b->srRatio(sr_, sr_comp.load(std::memory_order_relaxed));
        const double eff_spd = static_cast<double>(spd) * sr_ratio;
        const float gn = gain.load(std::memory_order_relaxed);
        const bool lp = loop.load(std::memory_order_relaxed);
        double s0 = std::clamp(static_cast<double>(range_a.load()), 0.0, 1.0) * frames;
        double s1 = std::clamp(static_cast<double>(range_b.load()), 0.0, 1.0) * frames;
        if (s1 < s0 + 2.0) { s0 = 0.0; s1 = frames; }
        const int is0 = static_cast<int>(s0);
        const int is1 = static_cast<int>(s1);
        const double len = s1 - s0;
        const double step = fade_ms.load() > 0.0f ? 1000.0 / (static_cast<double>(fade_ms.load()) * sr_) : 1.0;
        const double scrub_alpha = 1.0 - std::exp(-1.0 / (0.012 * static_cast<double>(sr_)));
        const double env_alpha = 1.0 - std::exp(-1.0 / (0.008 * static_cast<double>(sr_)));

        if (seek_pending.exchange(false, std::memory_order_acq_rel)) {
            const double target = std::clamp(seek_to.load(std::memory_order_relaxed), 0.0, static_cast<double>(frames - 1));
            if (!scrub && gain_env_ > 1e-4 && std::fabs(target - dsp_pos_) > 1.0) {
                xfade_p_ = dsp_pos_;
                xfade_ = 1.0;
                const double xms = std::clamp(static_cast<double>(fade_ms.load()), 3.0, 20.0);
                xfade_step_ = 1000.0 / (xms * static_cast<double>(sr_));
            } else {
                xfade_ = 0.0;
            }
            dsp_pos_ = target;
            scrub_s1_ = target;
        }
        if (scrub && !was_scrub_) {
            scrub_s1_ = dsp_pos_;
            xfade_ = 0.0;
            scrub_env_ = gain_env_;
        } else if (!scrub && was_scrub_) {
            gain_env_ = scrub_env_;
        }
        was_scrub_ = scrub;

        for (int i = 0; i < n; ++i) {
            if (scrub) {
                const double target = std::clamp(scrub_target.load(std::memory_order_relaxed), 0.0, static_cast<double>(frames - 1));
                scrub_s1_ += scrub_alpha * (target - scrub_s1_);
                const double prev = dsp_pos_;
                dsp_pos_ = std::clamp(dsp_pos_ + scrub_alpha * (scrub_s1_ - dsp_pos_), 0.0, static_cast<double>(frames - 1));
                const double vel = std::fabs(dsp_pos_ - prev);
                const double want_env = std::clamp(vel / 0.015, 0.0, 1.0);
                scrub_env_ += env_alpha * (want_env - scrub_env_);
                const float g = static_cast<float>(scrub_env_) * gn;
                if (g > 1e-6f) {
                    for (int c = 0; c < nb && c < out_ch_; ++c) {
                        if (!ch[c].v) continue;
                        out[static_cast<size_t>(c) * static_cast<size_t>(n) + static_cast<size_t>(i)] =
                            cubicRead(ch[c].v, ch[c].n, dsp_pos_, false, 0, ch[c].n) * g;
                    }
                }
                continue;
            }

            const bool want = playing.load(std::memory_order_relaxed) && !paused.load(std::memory_order_relaxed);
            if (!want && gain_env_ <= 0.0) {
                if (stop_req.exchange(false)) {
                    dsp_pos_ = spd >= 0.0f ? s0 : s1 - 1.0;
                    scrub_s1_ = dsp_pos_;
                    xfade_ = 0.0;
                }
                continue;
            }
            if (dsp_pos_ >= s1 || dsp_pos_ < s0) {
                if (lp) {
                    dsp_pos_ = dsp_pos_ >= s1 ? s0 + std::fmod(dsp_pos_ - s0, len) : s1 - std::fmod(s0 - dsp_pos_, len);
                } else {
                    playing.store(false, std::memory_order_release);
                    paused.store(false, std::memory_order_release);
                    notify_done.store(true, std::memory_order_release);
                    gain_env_ = 0.0;
                    xfade_ = 0.0;
                    dsp_pos_ = spd >= 0.0f ? s0 : s1 - 1.0;
                    scrub_s1_ = dsp_pos_;
                    break;
                }
            }
            gain_env_ = want ? std::min(1.0, gain_env_ + step) : std::max(0.0, gain_env_ - step);
            const float g = static_cast<float>(gain_env_) * gn;
            const float xf = static_cast<float>(xfade_);
            for (int c = 0; c < nb && c < out_ch_; ++c) {
                if (!ch[c].v) continue;
                float s = cubicRead(ch[c].v, ch[c].n, dsp_pos_, lp, is0, is1);
                if (xf > 0.0f) {
                    const float fold = cubicRead(ch[c].v, ch[c].n, xfade_p_, lp, is0, is1);
                    s = s * (1.0f - xf) + fold * xf;
                }
                out[static_cast<size_t>(c) * static_cast<size_t>(n) + static_cast<size_t>(i)] = s * g;
            }
            dsp_pos_ += eff_spd;
            if (xfade_ > 0.0) {
                xfade_p_ += eff_spd;
                xfade_ = std::max(0.0, xfade_ - xfade_step_);
            }
        }
        pos.store(dsp_pos_, std::memory_order_release);
        if (b->node) {
            const uint8_t st = scrub ? ReaderPlaying : (paused.load() ? ReaderPaused : (playing.load() ? ReaderPlaying : ReaderIdle));
            b->node->setReader(link_.slot(), static_cast<float>(std::clamp(dsp_pos_ / frames, 0.0, 1.0)), st);
        }
    }

    // ------------------------------------------------------------------ transport
    void actPlay() {
        const int fr = frames_seen.load();
        const double p = seek_pending.load(std::memory_order_relaxed) ? seek_to.load(std::memory_order_relaxed) : pos.load();
        const double s0 = range_a.load() * fr, s1 = range_b.load() * fr;
        if (fr > 0 && (p < s0 || p >= s1)) setSeekSamples(speed.load() >= 0.0f ? s0 : s1 - 1.0);
        paused.store(false);
        playing.store(true, std::memory_order_release);
        repaint(gramsci::LAYER_MAIN);
    }
    void actStop() {
        playing.store(false);
        paused.store(false);
        scrubbing.store(false);
        stop_req.store(true);
        repaint(gramsci::LAYER_MAIN);
    }
    void actToggle() {
        if (!playing.load()) actPlay();
        else paused.store(!paused.load());
        repaint(gramsci::LAYER_MAIN);
    }
    void setSeekSamples(double samples) {
        const int fr = std::max(1, frames_seen.load());
        const double target = std::clamp(samples, 0.0, static_cast<double>(std::max(0, fr - 1)));
        seek_to.store(target, std::memory_order_relaxed);
        scrub_target.store(target, std::memory_order_relaxed);
        seek_pending.store(true, std::memory_order_release);
        pos.store(target, std::memory_order_release);
        repaint(gramsci::LAYER_MAIN);
    }
    void seekNorm(double n) {
        const int fr = std::max(1, frames_seen.load());
        setSeekSamples(std::clamp(n, 0.0, 1.0) * static_cast<double>(fr));
    }

    static constexpr float kHeaderH = 17.0f;
    bool expanded = true;
    int expanded_h = 0;

    void setExpanded(bool exp) {
        if (expanded == exp) return;
        if (!exp) expanded_h = std::max(height(), static_cast<int>(kDefaultHeight + kHeaderH));
        expanded = exp;
        setSize(width(), exp ? std::max(expanded_h, static_cast<int>(kDefaultHeight + kHeaderH)) : static_cast<int>(kHeaderH));
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ layout and drawing
    struct Layout {
        Rect play, stop, loopb, wave, name, time;
        bool has_wave = false;
        float btn = 14.0f, fs = 8.5f;
    };

    Layout layout() const {
        Layout L;
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float availH = std::max(1.0f, H - kHeaderH);
        const bool with_wave = availH >= kMinWaveHeight;
        const float barH = with_wave ? (availH >= 46.0f ? 22.0f : 18.0f) : availH;
        L.btn = with_wave ? (availH >= 46.0f ? 14.0f : 12.0f) : std::clamp(availH - 6.0f, 8.0f, 16.0f);
        L.fs = with_wave ? (availH >= 46.0f ? 8.5f : 8.0f) : std::clamp(std::round(availH * 0.4f), 7.5f, 9.0f);
        const float margin = W < 56.0f ? 4.0f : 6.0f;
        const float gap = with_wave ? (availH >= 46.0f ? 7.0f : 5.0f) : 5.0f;
        const float by = std::round(H - barH + (barH - L.btn) * 0.5f);
        float x = margin;
        L.play = {x, by, L.btn, L.btn}; x += L.btn + gap;
        L.stop = {x, by, L.btn, L.btn}; x += L.btn + gap;
        L.loopb = {x, by, L.btn, L.btn}; x += L.btn + gap;
        const float right = W - margin;
        const std::string t = timeText();
        const float tw = std::ceil(textWidth(t, L.fs)) + 2.0f;
        L.time = {right - tw, by + L.btn * 0.5f - L.fs * 0.5f, tw, L.fs};
        L.name = {x + 2.0f, L.time.y, std::max(0.0f, L.time.x - x - 6.0f), L.fs};
        if (with_wave) {
            const float pad = 4.0f;
            const float top = kHeaderH + (availH >= 46.0f ? 4.0f : 3.0f);
            L.wave = {pad, top, W - 2.0f * pad, H - barH - top - 2.0f};
            L.has_wave = L.wave.w >= 16.0f && L.wave.h >= 6.0f;
        }
        return L;
    }

    static std::string fmtSeconds(double s) {
        char b[32];
        const int m = static_cast<int>(s / 60.0);
        std::snprintf(b, sizeof(b), "%d'%04.1f", m, s - 60.0 * m);
        return b;
    }

    std::string timeText() const {
        const int fr = frames_seen.load();
        if (fr <= 0) return "--";
        return fmtSeconds(pos.load() / sr_) + " / " + fmtSeconds(fr / sr_);
    }

    static bool inRect(const Rect& r, float x, float y, float pad) {
        return x >= r.x - pad && x <= r.x + r.w + pad && y >= r.y - pad && y <= r.y + r.h + pad;
    }

    void draw(gramsci::Graphics& g) {
        namespace tr = gramsci::transport;
        const tr::Look k = look();
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        tr::drawBar(g, 0.0f, 0.0f, W, H, k);
        const float cy_h = kHeaderH * 0.5f;
        const gramsci::Color hdrCol = themed ? themed->surface : k.bar;
        g.setColor(hdrCol);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, kHeaderH - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(borderColor().withAlpha(0.5f));
            g.drawLine(1.0f, kHeaderH, W - 1.0f, kHeaderH, 1.0f);
        }
        drawObjectName(g, "gr.play~", 8.0f, cy_h, 8.5f, k.icon, hdrCol);
        g.setColor(k.icon.withAlpha(0.75f));
        const float cd = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy_h + cd, W - 11.0f, cy_h - cd, 1.4f);
        g.drawLine(W - 11.0f, cy_h - cd, W - 8.0f, cy_h + cd, 1.4f);
        if (!expanded) return;

        const Layout L = layout();
        auto b = link_.get();
        const bool ok = b && b->ok();
        if (L.has_wave) {
            const int fr = frames_seen.load();
            const float a = range_a.load(), e = range_b.load();
            tr::drawWaveWell(g, L.wave.x, L.wave.y, L.wave.w, L.wave.h, wellColor(), borderColor(), gridColor());
            if (!mini_.empty()) {
                tr::drawMiniWave(g, L.wave.x, L.wave.y, L.wave.w, L.wave.h,
                                 mini_.mn.data(), mini_.mx.data(), mini_.cols, waveColor());
            } else if (L.wave.h >= 14.0f) {
                const std::string hint = link_.name.empty() ? "no buffer" : (ok ? "empty" : "unbound: " + link_.name);
                const float hw = std::min(L.wave.w - 8.0f, textWidth(hint, 8.0f) + 2.0f);
                g.setColor(k.icon.withAlpha(0.55f));
                drawTextCY(g, hint, L.wave.x + (L.wave.w - hw) * 0.5f, L.wave.y + L.wave.h * 0.5f, hw, 8.0f);
            }
            const float ux = L.wave.x + 1.5f;
            const float uw = std::max(1.0f, L.wave.w - 3.0f);
            if (a > 0.0f || e < 1.0f) {
                const float rx0 = ux + a * uw;
                const float rx1 = ux + e * uw;
                g.setColor(k.pause.withAlpha(0.18f));
                g.fillRect(rx0, L.wave.y + 1.0f, std::max(1.0f, rx1 - rx0), L.wave.h - 2.0f);
                g.setColor(k.pause.withAlpha(0.6f));
                g.drawLine(rx0, L.wave.y + 1.0f, rx0, L.wave.y + L.wave.h - 1.0f, 1.0f);
                g.drawLine(rx1, L.wave.y + 1.0f, rx1, L.wave.y + L.wave.h - 1.0f, 1.0f);
            }
            const float frac = fr > 0 ? std::clamp(static_cast<float>(pos.load() / fr), 0.0f, 1.0f) : 0.0f;
            tr::drawRuler(g, ux + frac * uw, L.wave.y, L.wave.h, paused.load() ? k.pause : k.head);
        }
        const tr::State st{false, playing.load(), paused.load(), loop.load()};
        tr::drawButton(g, {tr::Button::Play, L.play.x, L.play.y, L.play.w, true}, st, k);
        tr::drawButton(g, {tr::Button::Stop, L.stop.x, L.stop.y, L.stop.w, true}, st, k);
        tr::drawButton(g, {tr::Button::Loop, L.loopb.x, L.loopb.y, L.loopb.w, true}, st, k);
        if (show_name && L.name.w > 10.0f) {
            std::string label = link_.name.empty() ? "(no buffer)"
                                : (ok ? link_.name + "  " + std::to_string(b->channels()) + "ch"
                                      : link_.name + " (unbound)");
            g.setColor(ok ? nameColor() : k.rec);
            drawTextCY(g, label, L.name.x, L.name.y + L.name.h * 0.5f, L.name.w, L.fs);
        }
        g.setColor(k.icon.withAlpha(0.85f));
        const std::string t = timeText();
        drawTextCY(g, t, L.time.x, L.time.y + L.time.h * 0.5f, static_cast<float>(width()) - L.time.x, L.fs);
    }

    // ------------------------------------------------------------------ mouse
    enum class Drag { None, Seek, NewSel, MoveSel, MoveStart, MoveEnd };
    Drag drag_ = Drag::None;
    bool drag_moved_ = false;
    float drag_press_x_ = 0.0f;
    float drag_anchor_ = 0.0f, drag_init_a_ = 0.0f, drag_init_b_ = 1.0f;
    std::chrono::steady_clock::time_point last_click_{};
    float last_click_x_ = -1.0f, last_click_y_ = -1.0f;
    bool last_click_select_ = false;

    bool isShiftDown(int mods) const {
        if (mods & 1) return true;
#ifdef __APPLE__
        const CGEventFlags f = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
        if (f & kCGEventFlagMaskShift) return true;
#endif
        return false;
    }
    bool isSelectDown(int mods) const {
#ifdef __APPLE__
        (void)mods;
        return (CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState) & kCGEventFlagMaskCommand) != 0;
#else
        return (mods & 2) != 0;   // Pd reports Ctrl in run mode in the same bit as Alt
#endif
    }
    bool hasSelection() const {
        const float a = range_a.load(), b = range_b.load();
        return b - a > 1e-6f && (a > 1e-6f || b < 1.0f - 1e-6f);
    }
    float normToX(float n) const {
        const Layout L = layout();
        return L.wave.x + 1.5f + std::clamp(n, 0.0f, 1.0f) * std::max(1.0f, L.wave.w - 3.0f);
    }
    float minSel() const {
        const Layout L = layout();
        const float uw = std::max(1.0f, L.wave.w - 3.0f);
        const int fr = frames_seen.load();
        return std::clamp(std::max(3.0f / uw, fr > 0 ? 1.0f / static_cast<float>(fr) : 0.0f), 0.0f, 1.0f);
    }
    void emitRange() {
        t_atom a[2];
        SETFLOAT(&a[0], range_a.load());
        SETFLOAT(&a[1], range_b.load());
        outletAnything(1, gensym("selection"), 2, a);
    }
    void setRange(float a, float b, bool emit = true) {
        if (a > b) std::swap(a, b);
        a = std::clamp(a, 0.0f, 1.0f);
        b = std::clamp(b, 0.0f, 1.0f);
        range_a.store(a);
        range_b.store(b);
        if (emit) emitRange();
        repaint(gramsci::LAYER_MAIN);
    }

    double normFromMouse(float x) const {
        const Layout L = layout();
        const float ux = L.wave.x + 1.5f;
        const float uw = std::max(1.0f, L.wave.w - 3.0f);
        return std::clamp(static_cast<double>(x - ux) / static_cast<double>(uw), 0.0, 1.0);
    }
    void mousePressed(float x, float y, int, int mods) {
        const float W = static_cast<float>(width());
        if (y < kHeaderH) {
            if (!expanded || x >= W - 20.0f) setExpanded(!expanded);
            return;
        }
        if (!expanded) return;
        const Layout L = layout();
        drag_ = Drag::None;
        drag_moved_ = false;
        if (inRect(L.play, x, y, 3.0f)) actToggle();
        else if (inRect(L.stop, x, y, 3.0f)) actStop();
        else if (inRect(L.loopb, x, y, 3.0f)) { loop.store(!loop.load()); repaint(gramsci::LAYER_MAIN); }
        else if (L.has_wave && inRect(L.wave, x, y, 2.0f)) {
            const float normX = static_cast<float>(normFromMouse(x));
            const float a = range_a.load(), b = range_b.load();
            const bool select = isSelectDown(mods);
            drag_press_x_ = x;

            const auto now = std::chrono::steady_clock::now();
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click_).count();
            const bool dbl = elapsed < 400 && select == last_click_select_ &&
                             std::hypot(x - last_click_x_, y - last_click_y_) < 10.0f;
            last_click_ = dbl ? std::chrono::steady_clock::time_point{} : now;
            last_click_x_ = x;
            last_click_y_ = y;
            last_click_select_ = select;

            if (dbl) {
                if (select) setRange(0.0f, 1.0f);   // Cmd/Ctrl + double click clears the selection
                else seekNorm(normX);
                return;
            }

            if (isShiftDown(mods) && hasSelection() && normX >= a && normX <= b) {
                drag_ = Drag::MoveSel;
                drag_anchor_ = normX;
                drag_init_a_ = a;
                drag_init_b_ = b;
                return;
            }
            if (hasSelection() && std::fabs(x - normToX(a)) <= 6.0f) {
                drag_ = Drag::MoveStart;
                drag_init_b_ = b;
                return;
            }
            if (hasSelection() && std::fabs(x - normToX(b)) <= 6.0f) {
                drag_ = Drag::MoveEnd;
                drag_init_a_ = a;
                return;
            }
            if (select) {
                drag_ = Drag::NewSel;
                drag_anchor_ = normX;
                return;
            }
            drag_ = Drag::Seek;
            drag_press_x_ = x;
            seekNorm(normX);
        }
    }

    void mouseDragged(float x, float, float, float, int) {
        if (drag_ == Drag::None) return;
        if (!drag_moved_ && std::fabs(x - drag_press_x_) < 3.0f) return;
        drag_moved_ = true;
        if (drag_ == Drag::Seek) {
            const int fr = frames_seen.load();
            const double t = normFromMouse(x) * static_cast<double>(std::max(0, fr - 1));
            scrub_target.store(t, std::memory_order_release);
            scrubbing.store(true, std::memory_order_release);
            pos.store(t, std::memory_order_release);
            repaint(gramsci::LAYER_MAIN);
            return;
        }
        const float normX = static_cast<float>(normFromMouse(x));
        const float min_sel = minSel();
        switch (drag_) {
            case Drag::NewSel: {
                float lo = std::min(drag_anchor_, normX), hi = std::max(drag_anchor_, normX);
                if (hi - lo < min_sel) hi = std::min(1.0f, lo + min_sel);
                if (hi - lo < min_sel) lo = std::max(0.0f, hi - min_sel);
                setRange(lo, hi);
                break;
            }
            case Drag::MoveSel: {
                const float span = drag_init_b_ - drag_init_a_;
                const float start = std::clamp(drag_init_a_ + (normX - drag_anchor_), 0.0f, 1.0f - span);
                setRange(start, start + span);
                break;
            }
            case Drag::MoveStart:
                setRange(std::clamp(normX, 0.0f, std::max(0.0f, drag_init_b_ - min_sel)), drag_init_b_);
                break;
            case Drag::MoveEnd:
                setRange(drag_init_a_, std::clamp(normX, std::min(1.0f, drag_init_a_ + min_sel), 1.0f));
                break;
            default:
                break;
        }
    }
    void mouseReleased(float, float, int) {
        if (drag_ == Drag::Seek) scrubbing.store(false, std::memory_order_release);
        drag_ = Drag::None;
        drag_moved_ = false;
    }

    // ------------------------------------------------------------------ messages
    void setName(const std::string& name) {
        pending_name_ = name;
        link_.name = name;
        name_dirty_ = false;
        link_.rebind(this);
        refreshWave(true);
        emitBinding();
        checkChannels();
        repaint(gramsci::LAYER_ALL);
    }

    void onBang(int) {
        seekNorm(range_a.load());
        actPlay();
    }
    void onFloat(int, float f) {
        if (f != 0.0f) actPlay(); else actStop();
    }

    // true if handled; `fromProps` values arrive as one symbol per field (native panel)
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](int i, float d) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        auto flag = [&](bool cur) { return argc == 0 ? !cur : num(0, 1.0f) != 0.0f; };
        auto hexTo = [&](std::optional<gramsci::Color>& dst) {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL) dst = gramsci::Color::fromHex(argv[0].a_w.w_symbol->s_name);
            else dst.reset();
        };
        if (sel == "loop") loop.store(flag(loop.load()));
        else if (sel == "speed" || sel == "rate") speed.store(num(0, 1.0f));
        else if (sel == "srcomp") sr_comp.store(flag(sr_comp.load()));
        else if (sel == "sr") {
            const float v = std::max(0.0f, num(0, 0.0f));
            array_sr.store(v);
            link_.array_sr = v;
            link_.rebind(this);
        }
        else if (sel == "gain") gain.store(std::max(0.0f, num(0, 1.0f)));
        else if (sel == "fade") fade_ms.store(std::max(0.0f, num(0, 5.0f)));
        else if (sel == "start") range_a.store(std::clamp(num(0, 0.0f), 0.0f, 1.0f));
        else if (sel == "end") range_b.store(std::clamp(num(0, 1.0f), 0.0f, 1.0f));
        else if (sel == "channels") {
            forced_channels = std::clamp(static_cast<int>(num(0, 0.0f)), 0, gramsci::buffer::kMaxChannels);
            checkChannels();
            if (forced_channels > 0 && forced_channels != out_ch_) { const int s = canvas_suspend_dsp(); canvas_resume_dsp(s); }
        }
        else if (sel == "posrate") posrate = std::max(0.0f, num(0, 0.0f));
        else if (sel == "showname") show_name = flag(show_name);
        else if (sel == "fps" || sel == "guifps") setGuiFps(std::clamp(num(0, 30.0f), 1.0f, 120.0f));
        else if (sel == "bgcolor") hexTo(u_bg);
        else if (sel == "iconcolor") hexTo(u_icon);
        else if (sel == "playcolor") hexTo(u_play);
        else if (sel == "pausecolor") hexTo(u_pause);
        else if (sel == "poscolor") hexTo(u_pos);
        else if (sel == "wavecolor") hexTo(u_wave);
        else return false;
        return true;
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "play") { if (argc == 0 || num(0, 1.0f) != 0.0f) actPlay(); else actStop(); }
        else if (sel == "pause") {
            if (playing.load()) paused.store(argc == 0 ? !paused.load() : num(0, 1.0f) != 0.0f);
        }
        else if (sel == "resume") { if (playing.load()) paused.store(false); else actPlay(); }
        else if (sel == "stop") actStop();
        else if (sel == "seek") {
            if (argc >= 1) setSeekSamples(std::max(0.0, static_cast<double>(num(0))));
        }
        else if (sel == "seek_ms") {
            auto b = link_.get();
            const double bsr = b ? static_cast<double>(b->sourceSr(sr_)) : static_cast<double>(sr_);
            if (argc >= 1) setSeekSamples(std::max(0.0, static_cast<double>(num(0)) * bsr / 1000.0));
        }
        else if (sel == "seek_norm") { if (argc >= 1) seekNorm(num(0)); }
        else if (sel == "selection" || sel == "selection_ms") {
            if (argc >= 2) {
                float a = num(0), e = num(1);
                if (sel == "selection_ms") {
                    auto b = link_.get();
                    const float bsr = b ? b->sourceSr(sr_) : sr_;
                    const float tot = static_cast<float>(std::max(1, frames_seen.load())) / bsr * 1000.0f;
                    a /= tot; e /= tot;
                }
                range_a.store(std::clamp(std::min(a, e), 0.0f, 1.0f));
                range_b.store(std::clamp(std::max(a, e), 0.0f, 1.0f));
            } else { range_a.store(0.0f); range_b.store(1.0f); }
        }
        else if (sel == "buf" || sel == "buffer" || sel == "name") {
            setName(argc >= 1 && argv[0].a_type == A_SYMBOL ? argv[0].a_w.w_symbol->s_name : "");
        }
        else if (sel == "rebind") setName(link_.name);
        else if (sel == "info") emitInfo();
        else if (sel == "restart") { seekNorm(range_a.load()); actPlay(); }
        else if (!setParam(sel, argc, argv)) return;
        repaint(gramsci::LAYER_MAIN);
    }

    void emitInfo() {
        auto b = link_.get();
        const int fr = b ? b->frames() : 0;
        const float bsr = b ? b->sourceSr(sr_) : sr_;
        t_atom a[4];
        SETSYMBOL(&a[0], gensym(link_.name.c_str()));
        SETFLOAT(&a[1], static_cast<t_float>(b ? b->channels() : 0));
        SETFLOAT(&a[2], static_cast<t_float>(fr));
        SETFLOAT(&a[3], static_cast<t_float>(fr / bsr * 1000.0));
        outletAnything(1, gensym("info"), 4, a);
    }

    // ------------------------------------------------------------------ properties, presets
    void declareProperties(PropertyBuilder& b) {
        const gramsci::transport::Look k = look();
        b.section("Buffer");
        b.addText("Buffer name", "buf", link_.name.c_str());
        b.addInt("Output channels (0 = as the buffer)", "channels", forced_channels, 0, gramsci::buffer::kMaxChannels);
        b.addFloat("Array sample rate (0 = host)", "sr", array_sr.load(), 0.0f, 384000.0f);

        b.section("Playback");
        b.addBool("Loop", "loop", loop.load());
        b.addFloat("Speed", "speed", speed.load(), -16.0f, 16.0f);
        b.addBool("Sample rate compensation (@srcomp)", "srcomp", sr_comp.load());
        b.addFloat("Gain", "gain", gain.load(), 0.0f, 16.0f);
        b.addFloat("Fade (ms)", "fade", fade_ms.load(), 0.0f, 1000.0f);
        b.addFloat("Range start (0-1)", "start", range_a.load(), 0.0f, 1.0f);
        b.addFloat("Range end (0-1)", "end", range_b.load(), 0.0f, 1.0f);

        b.section("Output");
        b.addFloat("Position messages (Hz, 0 = off)", "posrate", posrate, 0.0f, 100.0f);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Show buffer name", "showname", show_name);
        b.addFloat("GUI fps", "fps", guiFps(), 1.0f, 120.0f);
        b.addColor("Background", "bgcolor", k.bar.toHex().c_str());
        b.addColor("Icons", "iconcolor", k.icon.toHex().c_str());
        b.addColor("Play", "playcolor", k.play.toHex().c_str());
        b.addColor("Pause", "pausecolor", k.pause.toHex().c_str());
        b.addColor("Position", "poscolor", k.head.toHex().c_str());
        b.addColor("Waveform", "wavecolor", waveColor().toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string m = method;
        if (m == "buf") {
            // the Pd thread applies it (the native panel runs on the interface thread)
            pending_name_ = (argc >= 1 && argv[0].a_type == A_SYMBOL) ? argv[0].a_w.w_symbol->s_name : "";
            name_dirty_ = true;
            link_.name = pending_name_;
            return;
        }
        if (setParam(m, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    bool savesProperty(const std::string&) const { return true; }

    void savePreset(StateWriter& w) {
        w.msg("buf", Atoms().s(link_.name.empty() ? "-" : link_.name));
        w.msg("loop", {loop.load() ? 1.0f : 0.0f});
        w.msg("speed", {speed.load()});
        w.msg("gain", {gain.load()});
        w.msg("selection", {range_a.load(), range_b.load()});
    }
    void applyPreset(const char* s, int argc, t_atom* argv) {
        if (std::string(s) == "buf" && argc >= 1 && argv[0].a_type == A_SYMBOL && std::string(argv[0].a_w.w_symbol->s_name) == "-") {
            setName("");
            return;
        }
        onAnything(0, gensym(s), argc, argv);
    }
    void presetOutput() {
        t_atom a;
        SETFLOAT(&a, loop.load() ? 1.0f : 0.0f);
        outletAnything(1, gensym("loop"), 1, &a);
        SETFLOAT(&a, speed.load());
        outletAnything(1, gensym("speed"), 1, &a);
    }
};

extern "C" void setup_gr0x2eplay_tilde(void) {
    GrPlay::registerClass("gr.play~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
