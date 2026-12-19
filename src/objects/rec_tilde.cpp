/**
 * @file rec_tilde.cpp
 * @brief gr.rec~ - records a multichannel signal into a named buffer (a gr.buf~ or Pd arrays) or straight
 *        to an audio file on disk.
 *
 * The buffer is found by name (see gr_buffer.h): `gr.rec~ voice` or `gr.rec~ @buf voice`. A gr.play~ (or
 * any reader of the buffer) can play while this object records. Only one recorder writes a buffer at a time.
 *
 * Messages: record [0|1], stop, bang (record), float (0 = stop, other = record), loop 0|1 (circular take),
 *   overdub 0|1 (add to what is there), start <a> / end <b> (normalized range of the buffer that is written),
 *   range <a> <b>, buf <name>, write <file> [<a> <b>] (writes the buffer or a normalized part to a WAV file),
 *   disk 0|1 (record to a file instead of the buffer), folder <dir>, file <name>, bits 16|24|32f,
 *   overwrite 0|1, info, rebind, fps, theme <name>, bgcolor/iconcolor/reccolor/poscolor, properties.
 * Outlet 0: recording 0|1 | done | stopped <pos> <wrapped> | bound <name> <channels> <frames> | unbound <name> |
 *   write <path> <channels> <frames> <ms> | writeerror <path> | overruns <n> | info <name> <channels> <frames> <ms>.
 */

#include "gramsci.hpp"
#include "gr_transport.h"
#include "gr_buffer.h"
#include "gr_wavwrite.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>

class GrRec : public gramsci::Object<GrRec> {
public:
    static constexpr float kDefaultHeight = 56.0f;
    static constexpr float kMinWaveHeight = 32.0f;
    struct Rect { float x = 0, y = 0, w = 0, h = 0; };

    std::atomic<bool> recording{false}, loop_rec{false}, overdub{false};
    std::atomic<bool> notify_done{false};
    std::atomic<uint32_t> rec_pos{0};
    std::atomic<bool> wrapped{false};
    std::atomic<float> range_a{0.0f}, range_b{1.0f};
    std::atomic<int> frames_seen{0};

    gramsci::buffer::Link link_;
    std::string pending_name_;
    bool name_dirty_ = false;
    const t_sample* in_vec_ = nullptr;
    int in_ch_ = 1;
    float sr_ = 48000.0f;
    int poll_div_ = 0;
    bool was_recording_ = false;
    std::string reported_key_;
    int reported_ch_ = -1;
    bool bound_reported_ = false;

    // files
    bool disk = false, overwrite = false;
    bool show_name = true;
    std::string folder, filename = "rec";
    gramsci::wavwrite::Format fmt = gramsci::wavwrite::Format::Pcm24;
    gramsci::wavwrite::DiskStream disk_;
    std::atomic<bool> disk_on_{false};            // the audio thread is pushing blocks
    std::atomic<float> disk_peak_{0.0f};
    std::vector<float> disk_hist_;
    bool disk_open_ = false;                      // a stream was started and its end has not been reported
    gramsci::wavwrite::WriteJobs jobs_;

    std::optional<gramsci::theme::Theme> themed;
    std::optional<gramsci::Color> u_bg, u_icon, u_rec, u_pos, u_wave;
    gramsci::buffer::MiniWave mini_;
    t_clock* clock_ = nullptr;

    ~GrRec() {
        if (clock_) clock_free(clock_);
        if (auto n = link_.node()) n->releaseWriter(this);
        link_.release(this);
    }

    void setup(const gramsci::ArgParser& p) {
        link_.zero = dollarZero();
        pending_name_ = p.getString("buf buffer name", p.getPositionalString(0, ""));
        loop_rec.store(p.getBool("loop looprec", false));
        overdub.store(p.getBool("overdub", false));
        const float a0 = std::clamp(p.getFloat("start", 0.0f), 0.0f, 1.0f);
        const float b0 = std::clamp(p.getFloat("end", 1.0f), 0.0f, 1.0f);
        range_a.store(std::min(a0, b0));
        range_b.store(std::max(a0, b0));
        disk = p.getBool("disk", false);
        overwrite = p.getBool("overwrite", false);
        show_name = p.getBool("showname", true);
        folder = p.getString("folder", "");
        filename = p.getString("file filename", "rec");
        fmt = gramsci::wavwrite::parseFormat(p.getString("bits", "").empty() ? std::to_string(static_cast<int>(p.getFloat("bits", 24.0f))) : p.getString("bits", ""));
        setGuiFps(std::clamp(p.getFloat("fps guifps", 30.0f), 1.0f, 120.0f));
        useTheme(p);
        optionalColorArg(p, "bgcolor bg", u_bg);
        optionalColorArg(p, "iconcolor", u_icon);
        optionalColorArg(p, "reccolor", u_rec);
        optionalColorArg(p, "poscolor", u_pos);
        optionalColorArg(p, "wavecolor", u_wave);

        expanded = !p.getBool("collapsed", false);
        const float initH = p.getFloat("height h", kDefaultHeight + kHeaderH);
        expanded_h = static_cast<int>(std::max(initH, kDefaultHeight + kHeaderH));
        hdr.siginlets = 1;
        hdr.inlets = 1;
        createOutlets(1);
        if (this->hasGui()) {
            setResizable(true, 80, static_cast<int>(kHeaderH), false);
            setSize(p.getFloat("width w", 240.0f), expanded ? initH : kHeaderH);
        }

        link_.name = pending_name_;
        link_.rebind(this);
        if (!disk) refreshWave(true);
        clock_ = clock_new(this, reinterpret_cast<t_method>(&GrRec::onTick));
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
        if (!disk && expanded) refreshWave(false);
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
        k.rec = u_rec.value_or(k.rec);
        k.head = u_pos.value_or(k.rechead);
        return k;
    }

    std::string baseDir() {
        t_glist* cnv = canvas();
        if (!cnv) cnv = canvas_getcurrent();
        return cnv ? canvas_getdir(cnv)->s_name : ".";
    }

    // ------------------------------------------------------------------ events and polling (Pd thread)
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
            outletAnything(0, gensym("bound"), 3, a);
        } else if (!link_.name.empty()) {
            t_atom a;
            SETSYMBOL(&a, gensym(link_.name.c_str()));
            outletAnything(0, gensym("unbound"), 1, &a);
        }
    }

    void emitState(bool on) {
        t_atom a;
        SETFLOAT(&a, on ? 1.0f : 0.0f);
        outletAnything(0, gensym("recording"), 1, &a);
    }

    void emitWritten(const gramsci::wavwrite::WriteResult& r) {
        if (!r.ok) {
            t_atom a;
            SETSYMBOL(&a, gensym(r.path.c_str()));
            outletAnything(0, gensym("writeerror"), 1, &a);
            return;
        }
        t_atom a[4];
        SETSYMBOL(&a[0], gensym(r.path.c_str()));
        SETFLOAT(&a[1], static_cast<t_float>(r.channels));
        SETFLOAT(&a[2], static_cast<t_float>(r.frames));
        SETFLOAT(&a[3], static_cast<t_float>(r.ms));
        outletAnything(0, gensym("write"), 4, a);
    }

    static void onTick(GrRec* self) {
        bool busy;
        {
            gramsci::StateLock lk(self->stateMutex());
            self->tick();
            busy = self->recording.load() || self->jobs_.busy() || self->disk_open_;
        }
        clock_delay(self->clock_, busy ? 1000.0 / static_cast<double>(self->guiFps()) : 100.0);
    }

    void tick() {
        const bool changed_name = name_dirty_;
        if (name_dirty_) {
            name_dirty_ = false;
            link_.name = pending_name_;
        }
        const bool rec = recording.load();
        ++poll_div_;
        if (changed_name || poll_div_ >= (rec ? 2 : 1)) {
            poll_div_ = 0;
            const bool moved = changed_name ? link_.rebind(this) : link_.poll(this);
            bool wave_changed = false;
            if (!disk) {
                auto b = link_.get();
                const bool force_arr = rec && b && !b->node;
                wave_changed = refreshWave(force_arr);
            }
            if (moved || changed_name) { emitBinding(); repaint(gramsci::LAYER_ALL); }
            else if (wave_changed && !rec) { repaint(gramsci::LAYER_MAIN); }
        }
        if (rec && disk) {
            const int cols = std::clamp(static_cast<int>(std::round(width() - 10.0f)), 16, 1024);
            disk_hist_.push_back(std::clamp(disk_peak_.exchange(0.0f, std::memory_order_relaxed), 0.0f, 1.0f));
            if (static_cast<int>(disk_hist_.size()) > cols)
                disk_hist_.erase(disk_hist_.begin(), disk_hist_.begin() + (static_cast<int>(disk_hist_.size()) - cols));
        }
        if (notify_done.exchange(false)) {
            if (auto n = link_.node()) n->releaseWriter(this);
            if (!disk) refreshWave(true);
            emitState(false);
            outletAnything(0, gensym("done"), 0, nullptr);
            repaint(gramsci::LAYER_MAIN);
        }
        if (disk_open_ && disk_.finished()) {
            disk_on_.store(false);
            gramsci::wavwrite::WriteResult r;
            r.path = disk_.path();
            r.channels = disk_.channels();
            r.frames = disk_.frames();
            r.ms = disk_.ms();
            r.ok = !disk_.failed();
            const uint32_t over = disk_.overruns();
            disk_.finish();
            disk_open_ = false;
            if (over) {
                t_atom a;
                SETFLOAT(&a, static_cast<t_float>(over));
                outletAnything(0, gensym("overruns"), 1, &a);
            }
            emitWritten(r);
            repaint(gramsci::LAYER_ALL);
        }
        for (const auto& r : jobs_.poll()) emitWritten(r);
        if (rec || was_recording_) repaint(gramsci::LAYER_MAIN);
        was_recording_ = rec;
    }

    // ------------------------------------------------------------------ DSP
    void dspSetup(t_signal** sp) {
        sr_ = sys_getsr() > 0.0f ? static_cast<float>(sys_getsr()) : 48000.0f;
        link_.rebind(this);
        in_vec_ = sp[0]->s_vec;
        in_ch_ = std::max(1, static_cast<int>(sp[0]->s_nchans));
        dsp_add(&GrRec::performCallback, 2, this, static_cast<t_int>(sp[0]->s_n));
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrRec*>(w[1])->perform(static_cast<int>(w[2]));
        return w + 3;
    }

    void perform(int n) {
        using namespace gramsci::buffer;
        if (!in_vec_ || !recording.load(std::memory_order_relaxed)) return;
        if (disk_on_.load(std::memory_order_acquire)) {
            const float* chans[kMaxChannels];
            const int nc = std::min(in_ch_, kMaxChannels);
            float pk = 0.0f;
            for (int c = 0; c < nc; ++c) {
                chans[c] = in_vec_ + static_cast<size_t>(c) * static_cast<size_t>(n);
                for (int i = 0; i < n; ++i) {
                    const float v = std::fabs(chans[c][i]);
                    if (v > pk) pk = v;
                }
            }
            float cur = disk_peak_.load(std::memory_order_relaxed);
            while (pk > cur && !disk_peak_.compare_exchange_weak(cur, pk, std::memory_order_relaxed)) {}
            disk_.push(chans, nc, n);
            return;
        }
        auto b = link_.get();
        if (!b) return;
        Chan ch[kMaxChannels];
        const int nb = std::min(b->channels(), kMaxChannels);
        int frames = -1;
        for (int c = 0; c < nb; ++c) {
            ch[c] = chanOf(b->ga[static_cast<size_t>(c)]);
            if (ch[c].v) frames = frames < 0 ? ch[c].n : std::min(frames, ch[c].n);
        }
        if (frames < 2) return;
        frames_seen.store(frames, std::memory_order_relaxed);
        uint32_t s0 = static_cast<uint32_t>(std::clamp(static_cast<double>(range_a.load()), 0.0, 1.0) * frames);
        uint32_t s1 = static_cast<uint32_t>(std::clamp(static_cast<double>(range_b.load()), 0.0, 1.0) * frames);
        if (s1 < s0 + 2) { s0 = 0; s1 = static_cast<uint32_t>(frames); }
        const bool circ = loop_rec.load(std::memory_order_relaxed);
        const bool add = overdub.load(std::memory_order_relaxed);
        const int nc = std::min(in_ch_, nb);
        uint32_t p = rec_pos.load(std::memory_order_relaxed);
        if (p < s0 || p > s1) p = s0;
        uint32_t written = 0;
        bool wrap = false, ended = false;
        for (int i = 0; i < n; ++i) {
            if (p >= s1) {
                if (circ) { p = s0; wrap = true; } else { ended = true; break; }
            }
            for (int c = 0; c < nc; ++c) {
                if (!ch[c].v || p >= static_cast<uint32_t>(ch[c].n)) continue;
                const float x = in_vec_[static_cast<size_t>(c) * static_cast<size_t>(n) + static_cast<size_t>(i)];
                ch[c].v[p].w_float = add ? ch[c].v[p].w_float + x : x;
            }
            ++p;
            ++written;
        }
        if (wrap) wrapped.store(true, std::memory_order_relaxed);
        if (!circ && p >= s1) ended = true;
        rec_pos.store(p, std::memory_order_release);
        if (b->node) {
            b->node->sr.store(sr_, std::memory_order_relaxed);
            b->node->advanceWrite(p, written, wrap);
        }
        if (ended) {
            recording.store(false, std::memory_order_release);
            notify_done.store(true, std::memory_order_release);
        }
    }

    // ------------------------------------------------------------------ transport
    bool startDisk() {
        const std::string path = gramsci::wavwrite::uniquePath(gramsci::wavwrite::joinPath(baseDir(), folder, filename), overwrite);
        if (!disk_.start(path, in_ch_, sr_, fmt)) {
            pd_error(&hdr.pd, "gr.rec~: cannot write '%s'", path.c_str());
            return false;
        }
        disk_peak_.store(0.0f, std::memory_order_relaxed);
        disk_hist_.clear();
        disk_open_ = true;
        disk_on_.store(true, std::memory_order_release);
        return true;
    }

    void actRecord(bool start) {
        if (start) {
            if (recording.load() || (disk_open_ && disk_.running())) return;
            if (disk) {
                if (!startDisk()) return;
            } else {
                link_.rebind(this);
                auto b = link_.get();
                if (!b || !b->ok() || b->frames() < 2) {
                    pd_error(&hdr.pd, "gr.rec~: no buffer named '%s'", link_.name.c_str());
                    return;
                }
                if (b->node && !b->node->claimWriter(this)) {
                    pd_error(&hdr.pd, "gr.rec~: buffer '%s' is already being recorded by another object", link_.name.c_str());
                    return;
                }
                frames_seen.store(b->frames(), std::memory_order_relaxed);
                rec_pos.store(static_cast<uint32_t>(range_a.load() * static_cast<float>(b->frames())), std::memory_order_release);
                wrapped.store(false);
                if (b->node) {
                    b->node->sr.store(sr_, std::memory_order_relaxed);
                    b->node->write_wrapped.store(false);
                }
            }
            recording.store(true, std::memory_order_release);
            emitState(true);
        } else {
            const bool was = recording.exchange(false, std::memory_order_acq_rel);
            if (disk_open_) disk_.requestStop();
            disk_on_.store(false, std::memory_order_release);
            if (auto n = link_.node()) n->releaseWriter(this);
            if (!disk) refreshWave(true);
            if (was) {
                emitState(false);
                if (!disk_open_ && loop_rec.load()) {
                    t_atom a[2];
                    SETFLOAT(&a[0], static_cast<t_float>(rec_pos.load()));
                    SETFLOAT(&a[1], wrapped.load() ? 1.0f : 0.0f);
                    outletAnything(0, gensym("stopped"), 2, a);
                }
            }
        }
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ write <file> [a b]
    void writeFile(int argc, t_atom* argv) {
        if (argc < 1 || argv[0].a_type != A_SYMBOL) {
            pd_error(&hdr.pd, "gr.rec~: write needs a file name");
            return;
        }
        link_.rebind(this);
        auto b = link_.get();
        if (!b || !b->ok()) {
            pd_error(&hdr.pd, "gr.rec~: no buffer named '%s'", link_.name.c_str());
            return;
        }
        const int frames = b->frames();
        double a = 0.0, e = 1.0;
        if (argc >= 3 && argv[1].a_type == A_FLOAT && argv[2].a_type == A_FLOAT) {
            a = std::clamp(static_cast<double>(atom_getfloat(&argv[1])), 0.0, 1.0);
            e = std::clamp(static_cast<double>(atom_getfloat(&argv[2])), 0.0, 1.0);
            if (e < a) std::swap(a, e);
        }
        const int i0 = static_cast<int>(a * frames), i1 = std::max(i0 + 1, static_cast<int>(e * frames));
        std::vector<std::vector<float>> data;
        for (auto* ga : b->ga) {
            const gramsci::buffer::Chan c = gramsci::buffer::chanOf(ga);
            if (!c.v) continue;
            std::vector<float> v(static_cast<size_t>(std::max(0, std::min(i1, c.n) - i0)));
            for (size_t i = 0; i < v.size(); ++i) v[i] = c.v[static_cast<size_t>(i0) + i].w_float;
            data.push_back(std::move(v));
        }
        if (data.empty() || data[0].empty()) return;
        const std::string path = gramsci::wavwrite::uniquePath(
            gramsci::wavwrite::joinPath(baseDir(), folder, argv[0].a_w.w_symbol->s_name), overwrite);
        const float write_sr = b->sourceSr(sr_);
        jobs_.start(path, std::move(data), write_sr, fmt);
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
        Rect rec, stop, loopb, wave, name, time;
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
        L.rec = {x, by, L.btn, L.btn}; x += L.btn + gap;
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
        if (disk) return disk_open_ ? fmtSeconds(disk_.ms() / 1000.0) : "disk";
        const int fr = frames_seen.load();
        if (fr <= 0) return "--";
        return fmtSeconds(rec_pos.load() / sr_) + " / " + fmtSeconds(fr / sr_);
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
        drawObjectName(g, "gr.rec~", 8.0f, cy_h, 8.5f, k.icon, hdrCol);
        g.setColor(k.icon.withAlpha(0.75f));
        const float cd = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy_h + cd, W - 11.0f, cy_h - cd, 1.4f);
        g.drawLine(W - 11.0f, cy_h - cd, W - 8.0f, cy_h + cd, 1.4f);
        if (!expanded) return;

        const Layout L = layout();
        const bool rec = recording.load();
        auto b = disk ? std::shared_ptr<const gramsci::buffer::Binding>() : link_.get();
        const bool ok = disk ? true : (b && b->ok());
        if (L.has_wave) {
            tr::drawWaveWell(g, L.wave.x, L.wave.y, L.wave.w, L.wave.h, wellColor(), borderColor(), gridColor());
            const float ux = L.wave.x + 1.5f;
            const float uw = std::max(1.0f, L.wave.w - 3.0f);
            if (!disk) {
                const int fr = frames_seen.load();
                const float a = range_a.load(), e = range_b.load();
                if (!mini_.empty()) {
                    tr::drawMiniWave(g, L.wave.x, L.wave.y, L.wave.w, L.wave.h,
                                     mini_.mn.data(), mini_.mx.data(), mini_.cols, waveColor());
                } else if (L.wave.h >= 14.0f) {
                    const std::string hint = link_.name.empty() ? "no buffer" : (ok ? "empty" : "unbound: " + link_.name);
                    const float hw = std::min(L.wave.w - 8.0f, textWidth(hint, 8.0f) + 2.0f);
                    g.setColor(k.icon.withAlpha(0.55f));
                    drawTextCY(g, hint, L.wave.x + (L.wave.w - hw) * 0.5f, L.wave.y + L.wave.h * 0.5f, hw, 8.0f);
                }
                if (a > 0.0f || e < 1.0f) {
                    const float rx0 = ux + a * uw;
                    const float rx1 = ux + e * uw;
                    g.setColor(k.rec.withAlpha(0.18f));
                    g.fillRect(rx0, L.wave.y + 1.0f, std::max(1.0f, rx1 - rx0), L.wave.h - 2.0f);
                    g.setColor(k.rec.withAlpha(0.6f));
                    g.drawLine(rx0, L.wave.y + 1.0f, rx0, L.wave.y + L.wave.h - 1.0f, 1.0f);
                    g.drawLine(rx1, L.wave.y + 1.0f, rx1, L.wave.y + L.wave.h - 1.0f, 1.0f);
                }
                const float frac = fr > 0 ? std::clamp(static_cast<float>(rec_pos.load()) / fr, 0.0f, 1.0f) : 0.0f;
                tr::drawRuler(g, ux + frac * uw, L.wave.y, L.wave.h, rec ? k.head : k.head.withAlpha(0.75f));
            } else if (!disk_hist_.empty()) {
                const int cols = std::clamp(static_cast<int>(std::round(width() - 10.0f)), 16, 1024);
                const float mid = L.wave.y + L.wave.h * 0.5f;
                const float half = std::max(1.0f, L.wave.h * 0.5f - 1.5f);
                const float sx = uw / static_cast<float>(cols);
                g.setColor(k.rec.withAlpha(0.85f));
                const int n = std::min(static_cast<int>(disk_hist_.size()), cols);
                for (int i = 0; i < n; ++i) {
                    const float mag = disk_hist_[static_cast<size_t>(i)] * half;
                    const float px = ux + (static_cast<float>(i) + 0.5f) * sx;
                    g.drawLine(px, mid - mag, px, std::max(mid + mag, mid - mag + 1.0f), 1.0f);
                }
                if (rec) {
                    const float ex = ux + std::min<float>(static_cast<float>(n), static_cast<float>(cols)) * sx;
                    tr::drawRuler(g, ex, L.wave.y, L.wave.h, k.head);
                }
            } else if (L.wave.h >= 14.0f) {
                const std::string hint = "disk: " + filename + ".wav";
                const float hw = std::min(L.wave.w - 8.0f, textWidth(hint, 8.0f) + 2.0f);
                g.setColor(k.icon.withAlpha(0.55f));
                drawTextCY(g, hint, L.wave.x + (L.wave.w - hw) * 0.5f, L.wave.y + L.wave.h * 0.5f, hw, 8.0f);
            }
        }
        const tr::State st{rec, false, false, loop_rec.load()};
        tr::drawButton(g, {tr::Button::Record, L.rec.x, L.rec.y, L.rec.w, true}, st, k);
        tr::drawButton(g, {tr::Button::Stop, L.stop.x, L.stop.y, L.stop.w, true}, st, k);
        tr::drawButton(g, {tr::Button::Loop, L.loopb.x, L.loopb.y, L.loopb.w, true}, st, k);
        if (show_name && L.name.w > 10.0f) {
            std::string label;
            if (disk) {
                label = "disk: " + filename;
            } else {
                label = link_.name.empty() ? "(no buffer)"
                        : (ok ? link_.name + "  " + std::to_string(b->channels()) + "ch"
                              : link_.name + " (unbound)");
            }
            g.setColor(ok ? nameColor() : k.rec);
            drawTextCY(g, label, L.name.x, L.name.y + L.name.h * 0.5f, L.name.w, L.fs);
        }
        g.setColor(k.icon.withAlpha(0.85f));
        const std::string t = timeText();
        drawTextCY(g, t, L.time.x, L.time.y + L.time.h * 0.5f, static_cast<float>(width()) - L.time.x, L.fs);
    }

    enum class Drag { None, NewSel, MoveSel, MoveStart, MoveEnd };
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
    double normFromMouse(float x) const {
        const Layout L = layout();
        const float ux = L.wave.x + 1.5f;
        const float uw = std::max(1.0f, L.wave.w - 3.0f);
        return std::clamp(static_cast<double>(x - ux) / static_cast<double>(uw), 0.0, 1.0);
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
        outletAnything(0, gensym("range"), 2, a);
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
        if (inRect(L.rec, x, y, 3.0f)) actRecord(!recording.load());
        else if (inRect(L.stop, x, y, 3.0f)) actRecord(false);
        else if (inRect(L.loopb, x, y, 3.0f)) { loop_rec.store(!loop_rec.load()); repaint(gramsci::LAYER_MAIN); }
        else if (!disk && L.has_wave && inRect(L.wave, x, y, 2.0f)) {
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
                if (select) setRange(0.0f, 1.0f);   // Cmd/Ctrl + double click clears the range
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
            }
        }
    }

    void mouseDragged(float x, float, float, float, int) {
        if (drag_ == Drag::None) return;
        if (!drag_moved_ && std::fabs(x - drag_press_x_) < 3.0f) return;
        drag_moved_ = true;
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
        drag_ = Drag::None;
        drag_moved_ = false;
    }

    // ------------------------------------------------------------------ messages
    void setName(const std::string& name) {
        pending_name_ = name;
        link_.name = name;
        name_dirty_ = false;
        link_.rebind(this);
        if (!disk) refreshWave(true);
        emitBinding();
        repaint(gramsci::LAYER_ALL);
    }

    void onBang(int) { actRecord(true); }
    void onFloat(int, float f) { actRecord(f != 0.0f); }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](int i, float d) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        auto flag = [&](bool cur) { return argc == 0 ? !cur : num(0, 1.0f) != 0.0f; };
        auto text = [&]() { return gramsci::atomsToText(argc, argv); };
        auto hexTo = [&](std::optional<gramsci::Color>& dst) {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL) dst = gramsci::Color::fromHex(argv[0].a_w.w_symbol->s_name);
            else dst.reset();
        };
        if (sel == "loop" || sel == "looprec") loop_rec.store(flag(loop_rec.load()));
        else if (sel == "overdub") overdub.store(flag(overdub.load()));
        else if (sel == "start") range_a.store(std::clamp(num(0, 0.0f), 0.0f, 1.0f));
        else if (sel == "end") range_b.store(std::clamp(num(0, 1.0f), 0.0f, 1.0f));
        else if (sel == "disk") { disk = flag(disk); if (!disk) refreshWave(true); }
        else if (sel == "showname") show_name = flag(show_name);
        else if (sel == "overwrite") overwrite = flag(overwrite);
        else if (sel == "folder") folder = (argc >= 1 && argv[0].a_type == A_SYMBOL && std::string(argv[0].a_w.w_symbol->s_name) == "-") ? "" : text();
        else if (sel == "file" || sel == "filename") filename = text().empty() ? "rec" : text();
        else if (sel == "bits") {
            fmt = argc >= 1 && argv[0].a_type == A_FLOAT ? gramsci::wavwrite::parseFormat(std::to_string(static_cast<int>(num(0, 24))))
                                                         : gramsci::wavwrite::parseFormat(text());
        }
        else if (sel == "fps" || sel == "guifps") setGuiFps(std::clamp(num(0, 30.0f), 1.0f, 120.0f));
        else if (sel == "bgcolor") hexTo(u_bg);
        else if (sel == "iconcolor") hexTo(u_icon);
        else if (sel == "reccolor") hexTo(u_rec);
        else if (sel == "poscolor") hexTo(u_pos);
        else if (sel == "wavecolor") hexTo(u_wave);
        else return false;
        return true;
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        auto num = [&](int i, float d = 0.0f) { return (i < argc && argv[i].a_type == A_FLOAT) ? atom_getfloat(&argv[i]) : d; };
        if (sel == "record" || sel == "rec") actRecord(argc == 0 || num(0, 1.0f) != 0.0f);
        else if (sel == "stop") actRecord(false);
        else if (sel == "range") {
            if (argc >= 2) {
                range_a.store(std::clamp(std::min(num(0), num(1)), 0.0f, 1.0f));
                range_b.store(std::clamp(std::max(num(0), num(1)), 0.0f, 1.0f));
            } else { range_a.store(0.0f); range_b.store(1.0f); }
        }
        else if (sel == "buf" || sel == "buffer" || sel == "name") {
            setName(argc >= 1 && argv[0].a_type == A_SYMBOL ? argv[0].a_w.w_symbol->s_name : "");
        }
        else if (sel == "rebind") setName(link_.name);
        else if (sel == "write") writeFile(argc, argv);
        else if (sel == "info") {
            auto b = link_.get();
            const int fr = b ? b->frames() : 0;
            t_atom a[4];
            SETSYMBOL(&a[0], gensym(link_.name.c_str()));
            SETFLOAT(&a[1], static_cast<t_float>(b ? b->channels() : 0));
            SETFLOAT(&a[2], static_cast<t_float>(fr));
            SETFLOAT(&a[3], static_cast<t_float>(fr / sr_ * 1000.0));
            outletAnything(0, gensym("info"), 4, a);
        }
        else if (!setParam(sel, argc, argv)) return;
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ properties, presets
    void declareProperties(PropertyBuilder& b) {
        const gramsci::transport::Look k = look();
        b.section("Buffer");
        b.addText("Buffer name", "buf", link_.name.c_str());
        b.addBool("Circular recording (loop)", "loop", loop_rec.load());
        b.addBool("Overdub (add to the contents)", "overdub", overdub.load());
        b.addFloat("Range start (0-1)", "start", range_a.load(), 0.0f, 1.0f);
        b.addFloat("Range end (0-1)", "end", range_b.load(), 0.0f, 1.0f);

        b.section("File");
        b.addBool("Record to disk (no buffer)", "disk", disk);
        b.addText("Folder (empty = patch folder)", "folder", folder.c_str());
        b.addText("File name", "filename", filename.c_str());
        b.addCombo("Bits", "bits", fmt == gramsci::wavwrite::Format::Pcm16 ? 0 : fmt == gramsci::wavwrite::Format::Pcm24 ? 1 : 2,
                   {"16", "24", "32f"});
        b.addBool("Overwrite (otherwise -1, -2...)", "overwrite", overwrite);

        b.section("Appearance");
        themeProperty(b);
        b.addBool("Show buffer name", "showname", show_name);
        b.addFloat("GUI fps", "fps", guiFps(), 1.0f, 120.0f);
        b.addColor("Background", "bgcolor", k.bar.toHex().c_str());
        b.addColor("Icons", "iconcolor", k.icon.toHex().c_str());
        b.addColor("Record", "reccolor", k.rec.toHex().c_str());
        b.addColor("Position", "poscolor", k.head.toHex().c_str());
        b.addColor("Waveform", "wavecolor", waveColor().toHex().c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string m = method;
        if (m == "buf") {
            pending_name_ = (argc >= 1 && argv[0].a_type == A_SYMBOL) ? argv[0].a_w.w_symbol->s_name : "";
            name_dirty_ = true;
            link_.name = pending_name_;
            return;
        }
        if (m == "bits") {                       // combo index
            const int i = argc >= 1 ? static_cast<int>(atom_getfloat(&argv[0])) : 1;
            fmt = i <= 0 ? gramsci::wavwrite::Format::Pcm16 : i == 1 ? gramsci::wavwrite::Format::Pcm24 : gramsci::wavwrite::Format::Float32;
            return;
        }
        if (setParam(m, argc, argv)) repaint(gramsci::LAYER_ALL);
    }

    bool savesProperty(const std::string&) const { return true; }

    void savePreset(StateWriter& w) {
        w.msg("buf", Atoms().s(link_.name.empty() ? "-" : link_.name));
        w.msg("loop", {loop_rec.load() ? 1.0f : 0.0f});
        w.msg("overdub", {overdub.load() ? 1.0f : 0.0f});
        w.msg("range", {range_a.load(), range_b.load()});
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
        SETFLOAT(&a, loop_rec.load() ? 1.0f : 0.0f);
        outletAnything(0, gensym("loop"), 1, &a);
    }
};

extern "C" void setup_gr0x2erec_tilde(void) {
    GrRec::registerClass("gr.rec~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
