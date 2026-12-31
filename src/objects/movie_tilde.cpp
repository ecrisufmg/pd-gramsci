/**
 * @file movie_tilde.cpp
 * @brief [gr.movie~]: resizable movie player (mp4, mov, m4v, gif) with multichannel audio
 *
 * Each open file becomes a `Media` with its own thread: it decodes the audio into a ring, picks the video
 * frame matching the current position, resizes it and delivers the image. At negative speed the audio is
 * read in blocks backwards and the video in stretches decoded forwards and kept. The Pd thread owns the
 * position (the master clock is the audio perform; with DSP off, Pd's logical clock).
 * Delivery: Pd Vanilla = PPM for the Tk image; PlugData = texture (plugdata_gpu.hpp).
 * Outlets: 0 = multichannel signal (use [snake~ out]), 1 = messages (loaded, done, pos, error).
 * Themes (gr_theme.h): @theme, message `theme name` and [; gramsci-theme name(.
 */
#include "gramsci.hpp"
#include "gr_movie.h"
#include "gr_transport.h"
#include "plugdata_gpu.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace {

constexpr int kMaxChannels = 64;
constexpr double kSilentRate = 48000.0;   // timeline of files without audio
constexpr float kMaxSpeed = 4.0f;
constexpr size_t kSegmentBytes = 96u << 20;   // memory of each stretch of frames (reverse)
constexpr float kTransportH = 34.0f;          // transport bar, as in gr.buf~

// The timeline grows (or goes negative) on every turn of the loop
inline int64_t floorDiv(int64_t a, int64_t b) { return a / b - ((a % b) != 0 && ((a % b) < 0) != (b < 0) ? 1 : 0); }
inline int64_t floorMod(int64_t a, int64_t b) { return a - floorDiv(a, b) * b; }
inline double wrapPos(double a, double b) { const double m = std::fmod(a, b); return m < 0.0 ? m + b : m; }

enum Mode { Fit = 0, Fill = 1, Stretch = 2 };
const char* const kModeNames[] = {"fit", "fill", "stretch"};

// How the image is to be composed (written by the Pd thread, read by the file thread)
struct Display {
    std::mutex m;
    int w = 320, h = 180;
    int mode = Fit;
    bool vanilla = false;        // publish through the Tk image
    float fps = 30.0f;
    uint8_t bg[3] = {0, 0, 0};   // r g b
    uint32_t rev = 1;
    // transport bar already drawn (BGRA, w * barH), pasted under the image
    std::vector<uint8_t> bar;
    int barH = 0;
    uint32_t barRev = 0;
};

struct Picture {
    std::vector<uint8_t> bgra;
    int w = 0, h = 0;
};

class Media {
public:
    using Present = std::function<void(const Picture&)>;

    std::atomic<int> state{0};                 // 0 opening, 1 ready, -1 error
    // valid after state != 0
    std::string error;
    gr_movie::Info info;
    double rate = kSilentRate;                 // frames per second of the timeline
    int64_t length = 1;                        // frames in one pass
    int nch = 0;                               // audio channels (0 = no audio)

    // audio ring, indexed by the timeline (grows on every turn of the loop)
    std::vector<float> ring;
    int64_t cap = 0;
    std::atomic<int64_t> ringBegin{0}, ringEnd{0}, readPos{0}, seekTo{0};
    std::atomic<int> direction{1};             // playback direction
    std::atomic<uint32_t> wantEpoch{1}, ringEpoch{0};
    std::atomic<double> videoTime{0.0};        // seconds within the file

    std::mutex picMutex;
    Picture picture;
    std::atomic<uint64_t> picSeq{0};

    Media(std::string path, Display& display, Present present)
        : path_(std::move(path)), display_(display), present_(std::move(present)) {
        thread_ = std::thread([this] { run(); });
    }

    ~Media() {
        quit_.store(true);
        if (thread_.joinable()) thread_.join();
    }

private:
    std::string path_;
    Display& display_;
    Present present_;
    std::atomic<bool> quit_{false};
    std::thread thread_;

    // ------------------------------------------------------------ audio: window [ringBegin, ringEnd)
    struct AudioState {
        std::vector<float> pending;
        size_t pendingAt = 0;
        int64_t streamAt = INT64_MIN;          // timeline frame that the sequential read returns
        uint32_t epoch = 0;
    };

    float* slot(int64_t index) { return &ring[static_cast<size_t>(floorMod(index, cap)) * static_cast<size_t>(nch)]; }

    // Empties the window around `at`, leaving it ready to grow in direction `dir`
    void resetRing(AudioState& a, int64_t at, int dir) {
        const int64_t anchor = dir > 0 ? std::max(floorDiv(at, length) * length, at - 8)
                                       : std::min((floorDiv(at, length) + 1) * length, at + 8);
        ringEnd.store(anchor);
        ringBegin.store(anchor);
        a.streamAt = INT64_MIN;
    }

    bool fillAudio(gr_movie::Source& src, AudioState& a) {
        const uint32_t epoch = wantEpoch.load(std::memory_order_acquire);
        const int dir = direction.load(std::memory_order_relaxed);
        if (epoch != a.epoch) {
            const int64_t target = seekTo.load();
            resetRing(a, target, dir);
            ringEpoch.store(epoch, std::memory_order_release);
            a.epoch = epoch;
        }
        const int64_t keep = cap / 4;          // history kept behind the position (reversing without a gap)
        const int64_t at = readPos.load(std::memory_order_acquire);
        if (at < ringBegin.load() - cap / 2 || at > ringEnd.load() + cap / 2) resetRing(a, at, dir);
        return dir > 0 ? fillForward(src, a, keep) : fillBackward(src, a, keep);
    }

    bool fillForward(gr_movie::Source& src, AudioState& a, int64_t keep) {
        bool worked = false;
        const size_t fileCh = static_cast<size_t>(info.channels);
        for (int rounds = 0; rounds < 12 && !quit_.load(); ++rounds) {   // slack before the video weighs in
            const int64_t end = ringEnd.load(std::memory_order_relaxed);
            const int64_t space = cap - keep - (end - readPos.load(std::memory_order_acquire));
            if (space < 256) break;
            const int64_t passStart = floorDiv(end, length) * length, passEnd = passStart + length;
            if (a.streamAt != end || end == passStart) {
                src.seekAudio(static_cast<double>(end - passStart) / rate);
                a.pending.clear();
                a.pendingAt = 0;
                a.streamAt = end;
            }
            bool silence = false;
            if (a.pendingAt >= a.pending.size()) {
                a.pending.clear();
                a.pendingAt = 0;
                // the file may declare more channels than the limit: reads all and copies nch
                silence = src.readAudio(a.pending) == 0;
            }
            int64_t count = std::min<int64_t>({space, passEnd - end, 4096});
            if (!silence) count = std::min<int64_t>(count, static_cast<int64_t>((a.pending.size() - a.pendingAt) / fileCh));
            if (count <= 0) break;
            if (end + count - cap > ringBegin.load()) ringBegin.store(end + count - cap);
            for (int64_t i = 0; i < count; ++i) {
                if (silence) std::fill(slot(end + i), slot(end + i) + nch, 0.0f);
                else std::memcpy(slot(end + i), &a.pending[a.pendingAt + static_cast<size_t>(i) * fileCh], sizeof(float) * static_cast<size_t>(nch));
            }
            if (!silence) a.pendingAt += static_cast<size_t>(count) * fileCh;
            a.streamAt = end + count;
            ringEnd.store(end + count, std::memory_order_release);
            worked = true;
        }
        return worked;
    }

    // A block before the window: seeks, reads forwards and writes at once
    bool fillBackward(gr_movie::Source& src, AudioState& a, int64_t keep) {
        const int64_t begin = ringBegin.load(std::memory_order_relaxed);
        const int64_t space = cap - keep - (readPos.load(std::memory_order_acquire) - begin);
        const int64_t block = cap / 8;
        const int64_t passStart = floorDiv(begin - 1, length) * length;
        const int64_t count = std::min<int64_t>(block, begin - passStart);
        if (space < count || count <= 0) return false;
        const size_t fileCh = static_cast<size_t>(info.channels);
        std::vector<float> data;
        src.seekAudio(static_cast<double>(begin - count - passStart) / rate);
        while (data.size() < static_cast<size_t>(count) * fileCh && !quit_.load())
            if (src.readAudio(data) == 0) break;
        data.resize(static_cast<size_t>(count) * fileCh, 0.0f);
        a.streamAt = INT64_MIN;
        const int64_t first = begin - count;
        if (ringEnd.load() > first + cap) ringEnd.store(first + cap);
        for (int64_t i = 0; i < count; ++i)
            std::memcpy(slot(first + i), &data[static_cast<size_t>(i) * fileCh], sizeof(float) * static_cast<size_t>(nch));
        ringBegin.store(first, std::memory_order_release);
        return true;
    }

    // ------------------------------------------------------------ video
    // Stretch [from, to) of frames already decoded (reverse playback)
    struct Segment {
        std::vector<gr_movie::Frame> frames;
        double from = 0.0, to = 0.0;
        bool valid = false;
        bool covers(double t) const { return valid && t >= from - 1e-4 && t < to; }
        const gr_movie::Frame* find(double t) const {
            const gr_movie::Frame* best = nullptr;
            for (const auto& f : frames) {
                if (f.pts > t + 0.001) break;
                best = &f;
            }
            return best ? best : (frames.empty() ? nullptr : &frames.front());
        }
    };

    struct VideoState {
        gr_movie::Frame cur, next;
        bool haveCur = false, haveNext = false;
        uint32_t epoch = 0;
        double prevT = 0.0;
        bool reverse = false;
        Segment ready, build;
        bool building = false;
    };

    // Copy reduced to the size at which it will be shown (the memory of the stretches does not depend on the file)
    static gr_movie::Frame shrink(const gr_movie::Frame& f, int boxW, int boxH) {
        const double k = std::min(1.0, std::max(static_cast<double>(boxW) / f.width, static_cast<double>(boxH) / f.height));
        gr_movie::Frame out;
        out.width = std::max(1, static_cast<int>(std::lround(f.width * k)));
        out.height = std::max(1, static_cast<int>(std::lround(f.height * k)));
        out.stride = static_cast<size_t>(out.width) * 4u;
        out.pts = f.pts;
        out.duration = f.duration;
        auto px = std::make_shared<std::vector<uint8_t>>(out.stride * static_cast<size_t>(out.height));
        gr_movie::scale(f.data, f.width, f.height, f.stride, px->data(), out.width, out.height, out.stride);
        out.data = px->data();
        out.hold = px;
        return out;
    }

    void startSegment(gr_movie::Source& src, VideoState& v, double to, int boxW, int boxH) {
        const double fps = info.fps > 1.0 ? info.fps : 30.0;
        const double bytes = static_cast<double>(std::min(boxW, info.width)) * std::min(boxH, info.height) * 4.0;
        const double seconds = std::clamp(static_cast<double>(kSegmentBytes) / std::max(1.0, bytes) / fps, 0.25, 2.0);
        v.build = Segment{};
        v.build.to = to;
        v.build.from = std::max(0.0, to - seconds);
        v.building = src.seekVideo(v.build.from);
    }

    // A few frames at a time, so that the audio does not wait
    bool stepSegment(gr_movie::Source& src, VideoState& v, int boxW, int boxH) {
        if (!v.building) return false;
        for (int i = 0; i < 3; ++i) {
            gr_movie::Frame f;
            if (!src.nextVideo(f) || f.pts >= v.build.to - 1e-4) {
                v.building = false;
                v.build.valid = !v.build.frames.empty();
                break;
            }
            v.build.frames.push_back(shrink(f, boxW, boxH));
        }
        return true;
    }

    bool reverseVideo(gr_movie::Source& src, VideoState& v, double t, bool jump, int boxW, int boxH, bool& changed) {
        bool worked = false;
        if (jump || !v.reverse) {
            // shows the requested frame right away and starts the stretch that ends at it
            v.ready = Segment{};
            v.building = false;
            gr_movie::Frame f;
            if (src.seekVideo(t) && src.nextVideo(f)) {
                v.cur = f;
                v.haveCur = changed = true;
                startSegment(src, v, std::min(info.duration + 1.0, f.pts + f.duration), boxW, boxH);
            }
            v.reverse = true;
            return true;
        }
        if (!v.ready.covers(t) && v.build.covers(t)) {
            v.ready = std::move(v.build);
            v.build = Segment{};
        }
        if (v.ready.covers(t)) {
            const gr_movie::Frame* f = v.ready.find(t);
            if (f && (!v.haveCur || f->pts != v.cur.pts)) {
                v.cur = *f;
                v.haveCur = changed = true;
            }
            // next stretch: the previous one in the file (or the one at the end, when the loop wraps)
            if (!v.building && !v.build.valid) {
                const double to = v.ready.from > 1e-3 ? v.ready.from : info.duration + 1.0 / std::max(1.0, info.fps);
                startSegment(src, v, to, boxW, boxH);
                worked = true;
            }
        } else if (!v.building) {
            startSegment(src, v, std::min(info.duration + 1.0, t + 0.5 / std::max(1.0, info.fps)), boxW, boxH);
            worked = true;
        }
        return stepSegment(src, v, boxW, boxH) || worked;
    }

    bool updateVideo(gr_movie::Source& src, VideoState& v, int boxW, int boxH, bool& changed) {
        const uint32_t epoch = wantEpoch.load(std::memory_order_acquire);
        const int dir = direction.load(std::memory_order_relaxed);
        const double t = videoTime.load();
        bool jump = epoch != v.epoch;
        v.epoch = epoch;
        if (dir < 0) {
            // backwards, the loop wrap (jump from the beginning to the end) is expected
            jump = jump || (v.reverse && (t - v.prevT > 0.002 && !(v.prevT < 1.0 && t > info.duration - 1.0)));
            jump = jump || (v.reverse && v.prevT - t > 1.0);
            v.prevT = t;
            return reverseVideo(src, v, t, jump, boxW, boxH, changed);
        }
        jump = jump || v.reverse || !v.haveCur || t < v.prevT - 0.002 || t > v.prevT + 1.0 ||
               (v.haveNext && v.next.pts + 1.0 < t);
        v.prevT = t;
        if (v.reverse) {
            v.reverse = false;
            v.building = false;
            v.ready = Segment{};
            v.build = Segment{};
        }
        if (jump) {
            gr_movie::Frame f;
            if (src.seekVideo(t) && src.nextVideo(f)) {
                v.cur = f;
                v.haveCur = changed = true;
                v.haveNext = src.nextVideo(v.next);
            } else {
                v.haveNext = false;
            }
            return true;
        }
        bool worked = false;
        for (int skip = 0; skip < 4 && v.haveNext && v.next.pts <= t + 0.001; ++skip) {
            v.cur = v.next;
            changed = worked = true;
            v.haveNext = src.nextVideo(v.next);
        }
        return worked;
    }

    void run() {
        std::unique_ptr<gr_movie::Source> src = gr_movie::open(path_, error);
        if (!src) { state.store(-1, std::memory_order_release); return; }
        info = src->info;
        nch = std::min(info.channels, kMaxChannels);
        rate = nch > 0 ? info.sampleRate : kSilentRate;
        length = std::max<int64_t>(1, static_cast<int64_t>(std::llround(info.duration * rate)));
        if (nch > 0) {
            cap = static_cast<int64_t>(rate * 2.0);
            ring.assign(static_cast<size_t>(cap) * static_cast<size_t>(nch), 0.0f);
        }
        state.store(1, std::memory_order_release);

        AudioState audio;
        VideoState video;                       // declared after src: the frames die before it
        uint32_t shownRev = 0, shownBar = 0;
        bool changed = false;
        auto lastCompose = std::chrono::steady_clock::now() - std::chrono::seconds(1);

        while (!quit_.load()) {
            int w, h, mode, barH;
            bool vanilla;
            float fps;
            uint32_t rev, barRev;
            uint8_t bg[3];
            {
                std::lock_guard<std::mutex> lk(display_.m);
                w = display_.w; h = display_.h; mode = display_.mode; vanilla = display_.vanilla;
                fps = display_.fps; rev = display_.rev; barH = display_.barH; barRev = display_.barRev;
                std::memcpy(bg, display_.bg, 3);
            }
            const int videoH = std::max(1, h - barH);
            bool worked = false;
            if (nch > 0) worked = fillAudio(*src, audio);
            if (info.width > 0 && w > 0) worked = updateVideo(*src, video, w, videoH, changed) || worked;

            const auto now = std::chrono::steady_clock::now();
            const bool due = now - lastCompose >= std::chrono::microseconds(static_cast<int64_t>(900000.0f / std::max(1.0f, fps)));
            if (w > 0 && h > 0 && (rev != shownRev || (due && (changed || barRev != shownBar)))) {
                Picture pic;
                compose(pic, video.haveCur ? &video.cur : nullptr, w, h, videoH, mode, bg);
                {
                    std::lock_guard<std::mutex> lk(display_.m);
                    const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(barH) * 4u;
                    if (barH > 0 && barH < h && display_.w == w && display_.bar.size() == bytes)
                        std::memcpy(pic.bgra.data() + static_cast<size_t>(w) * static_cast<size_t>(h - barH) * 4u,
                                    display_.bar.data(), bytes);
                    barRev = display_.barRev;
                }
                if (vanilla && present_) present_(pic);
                {
                    std::lock_guard<std::mutex> lk(picMutex);
                    picture = std::move(pic);
                }
                picSeq.fetch_add(1, std::memory_order_release);
                shownRev = rev;
                shownBar = barRev;
                changed = false;
                lastCompose = now;
            }
            if (!worked) std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    }

    // Resized frame in the upper area (w x videoH) of a w x h image
    static void compose(Picture& pic, const gr_movie::Frame* f, int w, int h, int videoH, int mode, const uint8_t bg[3]) {
        pic.w = w;
        pic.h = h;
        pic.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        for (size_t i = 0; i + 3 < pic.bgra.size(); i += 4) {
            pic.bgra[i] = bg[2]; pic.bgra[i + 1] = bg[1]; pic.bgra[i + 2] = bg[0]; pic.bgra[i + 3] = 255;
        }
        const size_t stride = static_cast<size_t>(w) * 4u;
        if (!f || !f->data || f->width <= 0 || f->height <= 0) return;
        int sx = 0, sy = 0, sw = f->width, sh = f->height;
        int dx = 0, dy = 0, dw = w, dh = videoH;
        const double sa = static_cast<double>(sw) / sh, da = static_cast<double>(w) / videoH;
        if (mode == Fit) {
            if (sa > da) { dh = std::clamp(static_cast<int>(std::lround(w / sa)), 1, videoH); dy = (videoH - dh) / 2; }
            else { dw = std::clamp(static_cast<int>(std::lround(videoH * sa)), 1, w); dx = (w - dw) / 2; }
        } else if (mode == Fill) {
            if (sa > da) { sw = std::clamp(static_cast<int>(std::lround(f->height * da)), 1, f->width); sx = (f->width - sw) / 2; }
            else { sh = std::clamp(static_cast<int>(std::lround(f->width / da)), 1, f->height); sy = (f->height - sh) / 2; }
        }
        gr_movie::scale(f->data + static_cast<size_t>(sy) * f->stride + static_cast<size_t>(sx) * 4u, sw, sh, f->stride,
                        pic.bgra.data() + static_cast<size_t>(dy) * stride + static_cast<size_t>(dx) * 4u, dw, dh, stride);
    }
};

}  // namespace

class GrMovie : public gramsci::Object<GrMovie> {
public:
    Display display;
    std::unique_ptr<Media> media;
    t_clock* tick_clock = nullptr;

    bool playing = false;
    bool autoplay = false;
    std::string opened_name;      // as asked for (saved with the patch)
    int loop_req = -1;            // -1 = automatic (GIF loops, movie does not)
    bool loop = false;
    float speed = 1.0f;
    float volume = 1.0f;
    int channels_req = 0;         // 0 = those of the file
    float report_ms = 0.0f;
    gramsci::Color c_bg{0, 0, 0};
    bool transport = false;       // transport bar under the image
    gramsci::Color c_text{150, 160, 180}, c_play{60, 195, 120}, c_pause{225, 175, 45}, c_head{60, 195, 120};
    gramsci::Color c_bar{0, 0, 0};                                       // transport bar
    gramsci::Color c_title{200, 200, 200}, c_status{140, 140, 140};      // text without an image
    std::string bar_state;

    double pos = 0.0;             // frames in the timeline
    int64_t start_at = 0, stop_at = 1;   // limits of the current pass when there is no loop
    bool announced = false;
    bool done_pending = false;
    bool scrubbing = false;
    bool gpu_active = false;
    uint64_t uploaded_seq = 0, drawn_seq = 0;
    gramsci::PicSink pic;        // PlugData: [pic -receive name] behind the object (pixels)
    uint64_t dsp_count = 0, seen_dsp_count = 0;
    double last_tick = 0.0, last_report = 0.0, refresh_at = -1.0;
    std::string status = "no file";

    float sr = 48000.0f;
    int dsp_ch = 2;
    float gain = 1.0f;
    t_sample* out_vec = nullptr;

    // ------------------------------------------------------------------ tema
    void onTheme(const gramsci::theme::Theme& t) {
        const gramsci::transport::Look look = gramsci::transport::lookFrom(t);
        c_bar = look.bar;
        c_text = look.icon;
        c_play = look.play;
        c_pause = look.pause;
        c_head = look.head;
        c_title = t.text;
        c_status = t.textDim;
        setBackground(t.surface);
        bar_state.clear();                              // the bar is a cached image
        refresh_at = clock_getlogicaltime();            // publishes the frame again after the core redraws
    }

    // ------------------------------------------------------------------ creation
    void setup(const gramsci::ArgParser& p) {
        transport = p.getBool("transport", false);
        const float w = p.getFloat("width w", 320.0f);
        const float h = p.getFloat("height h", 180.0f + (transport ? kTransportH : 0.0f));
        autoplay = p.getBool("autoplay", false);
        if (p.has("loop")) loop_req = p.getBool("loop", true) ? 1 : 0;
        speed = std::clamp(p.getFloat("speed", 1.0f), -kMaxSpeed, kMaxSpeed);
        volume = std::max(0.0f, p.getFloat("volume gain", 1.0f));
        channels_req = std::clamp(static_cast<int>(p.getFloat("channels ch", 0.0f)), 0, kMaxChannels);
        report_ms = std::max(0.0f, p.getFloat("report", 0.0f));
        useTheme(p);
        // explicit colors win over the theme
        c_bg = colorArg(p, "bgcolor bg", c_bg);
        pic.set(p.getText("pic", ""));
        display.mode = modeIndex(p.getString("mode", "fit"), Fit);
        display.fps = std::clamp(p.getFloat("fps", 30.0f), 1.0f, 60.0f);
        c_head = colorArg(p, "headcolor", c_head);
        setBackground(c_bg);

        hdr.inlets = 1;
        createDspOutlets(1, 1);
        setResizable(true, 48, 32, false);
        setSize(w, h);
        display.w = width();
        display.h = height();
        if (channels_req > 0) dsp_ch = channels_req;

        tick_clock = clock_new(this, reinterpret_cast<t_method>(&GrMovie::onTick));

        std::string file = p.getString("file", "");
        if (file.empty() && p.positionalCount() > 0) file = p.getPositionalString(0, "");
        if (!file.empty()) openFile(file);
    }

    ~GrMovie() {
        gramsci::plugdataRelease(&hdr.pd.te_g);
        if (tick_clock) clock_free(tick_clock);
        stopRenderWorker();      // the drawing uses `media`
        media.reset();
    }

    static int modeIndex(const std::string& name, int fallback) {
        for (int i = 0; i < 3; ++i)
            if (name == kModeNames[i]) return i;
        return fallback;
    }

    void setBackground(const gramsci::Color& c) {
        c_bg = c;
        std::lock_guard<std::mutex> lk(display.m);
        display.bg[0] = c.r; display.bg[1] = c.g; display.bg[2] = c.b;
        ++display.rev;
    }

    void touchDisplay() {
        std::lock_guard<std::mutex> lk(display.m);
        ++display.rev;
    }

    void onZoomChanged() { onResized(width(), height()); }

    void onResized(int, int) {
        {
            std::lock_guard<std::mutex> lk(display.m);
            display.w = pictureWidth(); display.h = pictureHeight();
            ++display.rev;
        }
        // the core redraws in parallel: publishes the frame again right after
        refresh_at = clock_getlogicaltime();
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ file
    std::string resolvePath(const std::string& name) const {
        std::string n = name;
#ifdef _WIN32
        const char* home = std::getenv("USERPROFILE");
#else
        const char* home = std::getenv("HOME");
#endif
        if (n.rfind("~/", 0) == 0 && home) n = std::string(home) + n.substr(1);
        if (!n.empty() && n[0] == '/') return n;
#ifdef _WIN32
        // C:/..., C:\... e \\servidor\...
        if ((n.size() > 2 && std::isalpha(static_cast<unsigned char>(n[0])) && n[1] == ':' && (n[2] == '/' || n[2] == '\\')) ||
            (n.size() > 1 && n[0] == '\\' && n[1] == '\\')) return n;
#endif
        if (!canvas()) return n;
        const char* dir = canvas_getdir(canvas())->s_name;
        const std::string local = std::string(dir) + "/" + n;
        if (access(local.c_str(), R_OK) == 0) return local;
        char dirresult[MAXPDSTRING];
        char* nameresult = nullptr;
        const int fd = open_via_path(dir, n.c_str(), "", dirresult, &nameresult, MAXPDSTRING, 1);
        if (fd >= 0) {
            sys_close(fd);
            return std::string(dirresult) + "/" + nameresult;
        }
        return local;
    }

    void openFile(const std::string& name) {
        closeFile();
        opened_name = name;
        const std::string path = resolvePath(name);
        status = "loading...";
        playing = autoplay;
        media = std::make_unique<Media>(path, display, [this](const Picture& p) { writeFramePPM(p.bgra.data(), p.w, p.h); });
        touchDisplay();
        repaint(gramsci::LAYER_MAIN);
        last_tick = clock_getlogicaltime();
        clock_delay(tick_clock, 5.0);
    }

    void closeFile() {
        opened_name.clear();
        media.reset();
        pos = 0.0;
        start_at = 0;
        stop_at = 1;
        bar_state.clear();
        playing = announced = done_pending = scrubbing = false;
        gpu_active = false;
        uploaded_seq = drawn_seq = 0;
        status = "no file";
        repaint(gramsci::LAYER_MAIN);
    }

    // only after the clock has applied the file data (loop, end of the pass, channels)
    bool ready() const { return announced && media && media->state.load(std::memory_order_acquire) == 1; }
    double durationSec() const { return ready() ? media->info.duration : 0.0; }
    double positionSec() const {
        return ready() ? wrapPos(pos, static_cast<double>(media->length)) / media->rate : 0.0;
    }

    // ------------------------------------------------------------------ transporte
    void seekSeconds(double seconds) {
        if (!ready()) return;
        Media& m = *media;
        const int64_t target = std::clamp<int64_t>(static_cast<int64_t>(std::llround(seconds * m.rate)), 0, m.length - 1);
        pos = static_cast<double>(target);
        start_at = 0;
        stop_at = m.length;
        m.seekTo.store(target);
        m.readPos.store(target, std::memory_order_release);
        m.videoTime.store(static_cast<double>(target) / m.rate);
        m.wantEpoch.fetch_add(1, std::memory_order_release);
    }

    void play() {
        if (!media) return;
        if (ready() && !loop) {      // stopped at the end one is heading to: starts over from the other
            if (speed >= 0.0f && pos >= static_cast<double>(stop_at - 1)) seekSeconds(0.0);
            else if (speed < 0.0f && pos <= static_cast<double>(start_at))
                seekSeconds(static_cast<double>(media->length - 1) / media->rate);
        }
        playing = true;
        done_pending = false;
        last_tick = clock_getlogicaltime();
        clock_delay(tick_clock, 1.0);
    }

    void setSpeed(float value) {
        speed = std::clamp(value, -kMaxSpeed, kMaxSpeed);
        if (media && speed != 0.0f) media->direction.store(speed < 0.0f ? -1 : 1);
    }

    void setLoop(bool on) {
        loop = on;
        if (ready() && !loop) {
            start_at = floorDiv(static_cast<int64_t>(std::floor(pos)), media->length) * media->length;
            stop_at = start_at + media->length;
        }
    }

    // Advances `frames` timeline frames and handles the end (used with DSP off)
    void advance(double frames) {
        pos += frames;
        if (loop) return;
        if (frames >= 0.0 && pos >= static_cast<double>(stop_at)) finish(static_cast<double>(stop_at - 1));
        else if (frames < 0.0 && pos < static_cast<double>(start_at)) finish(static_cast<double>(start_at));
    }

    void finish(double at) {
        playing = false;
        pos = at;
        done_pending = true;
    }

    void publishPosition() {
        media->readPos.store(static_cast<int64_t>(std::floor(pos)), std::memory_order_release);
        media->videoTime.store(wrapPos(pos, static_cast<double>(media->length)) / media->rate);
    }

    // ------------------------------------------------------------------ DSP
    int wantedChannels() const {
        if (channels_req > 0) return channels_req;
        if (ready() && media->nch > 0) return media->nch;
        return 2;
    }

    void dspSetup(t_signal** sp) {
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0f;
        const int n = sp[0]->s_n;
        dsp_ch = wantedChannels();
        signal_setmultiout(&sp[1], dsp_ch);
        out_vec = sp[1]->s_vec;
        dsp_add(&GrMovie::performCallback, 2, this, static_cast<t_int>(n));
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrMovie*>(w[1])->perform(static_cast<int>(w[2]));
        return w + 3;
    }

    void perform(int n) {
        ++dsp_count;
        if (!out_vec) return;
        std::fill(out_vec, out_vec + static_cast<size_t>(dsp_ch) * static_cast<size_t>(n), 0.0f);
        const float g0 = gain, g1 = volume;
        gain = volume;
        if (!playing || !ready()) return;
        Media& m = *media;
        const double step = static_cast<double>(speed) * m.rate / sr;
        if (step == 0.0) return;
        const bool audio = m.nch > 0;
        if (audio && m.ringEpoch.load(std::memory_order_acquire) != m.wantEpoch.load(std::memory_order_relaxed)) return;
        const int64_t end = audio ? m.ringEnd.load(std::memory_order_acquire) : 0;
        const int64_t begin = audio ? m.ringBegin.load(std::memory_order_acquire) : 0;
        const int chans = std::min(dsp_ch, m.nch);
        for (int s = 0; s < n; ++s) {
            if (!loop && step > 0.0 && pos >= static_cast<double>(stop_at)) { finish(static_cast<double>(stop_at - 1)); break; }
            if (!loop && step < 0.0 && pos < static_cast<double>(start_at)) { finish(static_cast<double>(start_at)); break; }
            if (audio) {
                const int64_t i = static_cast<int64_t>(std::floor(pos));
                // still loading in the reading direction: waits
                if (i < begin || i >= end) break;
                if (step > 0.0 && (loop ? i + 3 : std::min(i + 3, stop_at)) > end) break;
                if (step < 0.0 && (loop ? i - 1 : std::max(i - 1, start_at)) < begin) break;
                const float f = static_cast<float>(pos - static_cast<double>(i));
                const float a = g0 + (g1 - g0) * static_cast<float>(s + 1) / static_cast<float>(n);
                for (int c = 0; c < chans; ++c) {
                    float y[4];
                    for (int k = 0; k < 4; ++k) {
                        const int64_t idx = i + k - 1;
                        if (!loop && idx >= stop_at) { y[k] = 0.0f; continue; }
                        const int64_t at = std::clamp(idx, begin, end - 1);
                        y[k] = m.ring[static_cast<size_t>(floorMod(at, m.cap)) * static_cast<size_t>(m.nch) + static_cast<size_t>(c)];
                    }
                    // 4-point cubic interpolation (the one of [tabread4~])
                    const float cminusb = y[2] - y[1];
                    out_vec[c * n + s] = a * (y[1] + f * (cminusb - 0.1666667f * (1.0f - f) *
                        ((y[3] - y[0] - 3.0f * cminusb) * f + (y[3] + 2.0f * y[0] - 3.0f * y[1]))));
                }
            }
            pos += step;
        }
        publishPosition();
    }

    // ------------------------------------------------------------------ interface clock
    static void onTick(GrMovie* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->tick();
    }

    void tick() {
        if (!media) return;
        const double elapsed = clock_gettimesince(last_tick);
        last_tick = clock_getlogicaltime();
        const int st = media->state.load(std::memory_order_acquire);
        bool just_loaded = false;

        if (st == -1) {
            const std::string msg = media->error;
            pd_error(this, "gr.movie~: %s", msg.c_str());
            closeFile();
            status = msg;
            repaint(gramsci::LAYER_MAIN);
            t_atom a;
            SETSYMBOL(&a, gensym(msg.c_str()));
            outletAnything(1, gensym("error"), 1, &a);
            return;
        }
        if (st == 1) {
            if (!announced) {
                announced = just_loaded = true;
                loop = loop_req >= 0 ? loop_req != 0 : media->info.still_loops;
                start_at = 0;
                stop_at = media->length;
                setSpeed(speed);
                if (speed < 0.0f) seekSeconds(static_cast<double>(media->length - 1) / media->rate);
                status.clear();
                if (wantedChannels() != dsp_ch) canvas_update_dsp();
            }
            if (playing && dsp_count == seen_dsp_count)          // DSP off
                advance(elapsed * 0.001 * speed * media->rate);
            seen_dsp_count = dsp_count;
            publishPosition();
            updateScreen();
        }

        // messages last: they may come back to this object
        const bool done = done_pending;
        done_pending = false;
        const bool report = report_ms > 0.0f && st == 1 && playing && clock_gettimesince(last_report) >= report_ms;
        float fps;
        { std::lock_guard<std::mutex> lk(display.m); fps = display.fps; }
        clock_delay(tick_clock, 1000.0 / fps);
        if (just_loaded) sendLoaded();
        if (report) { last_report = clock_getlogicaltime(); sendPosition(); }
        if (done) outletAnything(1, gensym("done"), 0, nullptr);
    }

    void sendLoaded() {
        if (!ready()) return;
        const gr_movie::Info& i = media->info;
        t_atom a[5];
        SETFLOAT(&a[0], static_cast<float>(i.duration));
        SETFLOAT(&a[1], static_cast<float>(i.width));
        SETFLOAT(&a[2], static_cast<float>(i.height));
        SETFLOAT(&a[3], static_cast<float>(media->nch));
        SETFLOAT(&a[4], static_cast<float>(i.fps));
        outletAnything(1, gensym("loaded"), 5, a);
    }

    void sendPosition() {
        t_atom a[2];
        const double d = durationSec(), p = positionSec();
        SETFLOAT(&a[0], static_cast<float>(p));
        SETFLOAT(&a[1], static_cast<float>(d > 0 ? p / d : 0.0));
        outletAnything(1, gensym("pos"), 2, a);
    }

    // ------------------------------------------------------------------ transport bar (as in gr.buf~)
    enum Btn { BtnPlay, BtnStop, BtnLoop };
    struct BtnRect { Btn id; float x, y, s; };
    static constexpr float kBtn = 16.0f;
    static constexpr float kPad = 6.0f;

    float barTop() const { return static_cast<float>(height()) - (transport ? kTransportH : 0.0f); }
    float trackWidth() const { return std::max(10.0f, static_cast<float>(width()) - 2.0f * kPad); }

    std::vector<BtnRect> buttons(float tbY) const {
        std::vector<BtnRect> v;
        float x = kPad + 2.0f;
        for (Btn id : {BtnPlay, BtnStop, BtnLoop}) {
            v.push_back({id, x, tbY + 15.0f, kBtn});
            x += kBtn + 10.0f;
        }
        return v;
    }

    std::string timeText() const {
        char t[64];
        const double cur = positionSec(), dur = durationSec();
        if (dur >= 2.0 || dur <= 0.0) std::snprintf(t, sizeof t, "%.2f / %.2f s", cur, dur);
        else std::snprintf(t, sizeof t, "%.1f / %.1f ms", cur * 1000.0, dur * 1000.0);
        return t;
    }

    void drawTransport(gramsci::Graphics& g, float tbY) {
        using gramsci::Color;
        const float W = static_cast<float>(width()), ww = trackWidth();
        const bool enabled = ready();
        const bool looping = enabled ? loop : loop_req == 1;
        const Color dim = c_text.withAlpha(0.3f), col = enabled ? c_text.withAlpha(0.85f) : dim;
        g.setColor(c_bar);
        g.fillRoundedRect(1.0f, tbY, W - 2.0f, kTransportH - 1.0f, 5.0f);

        // position track
        const float ty = tbY + 8.0f;
        g.setColor(c_text.withAlpha(0.35f));
        g.drawLine(kPad, ty, kPad + ww, ty, 1.0f);
        g.drawLine(kPad, ty - 3.0f, kPad, ty + 3.0f, 1.0f);
        g.drawLine(kPad + ww, ty - 3.0f, kPad + ww, ty + 3.0f, 1.0f);
        const double dur = durationSec();
        const float mx = kPad + (dur > 0.0 ? static_cast<float>(std::clamp(positionSec() / dur, 0.0, 1.0)) : 0.0f) * ww;
        gramsci::transport::drawMarker(g, mx, ty, c_head);

        for (const auto& b : buttons(tbY)) {
            if (b.id == BtnPlay) {
                if (enabled && playing) {                   // playing: pause icon (pause color)
                    g.setColor(c_pause);
                    const float u = b.s / 24.0f;
                    g.drawLine(b.x + 8.0f * u, b.y + 5.0f * u, b.x + 8.0f * u, b.y + 19.0f * u, 1.6f);
                    g.drawLine(b.x + 16.0f * u, b.y + 5.0f * u, b.x + 16.0f * u, b.y + 19.0f * u, 1.6f);
                } else {
                    g.setColor(enabled ? c_play : dim);
                    g.drawLucideIcon("chevron-right", b.x, b.y, b.s, 1.6f, false);
                }
            } else if (b.id == BtnStop) {
                g.setColor(col);
                g.drawLucideIcon("square", b.x, b.y, b.s, 1.4f, false);
            } else {
                g.setColor(looping && enabled ? c_play : col);
                g.drawLucideIcon("repeat-2", b.x, b.y, b.s, 1.4f, false);
            }
        }

        // time, right aligned (only if it fits after the buttons)
        const std::string t = timeText();
        const float tw = textWidth(t, 8.0f);
        if (kPad + ww - tw - 2.0f > kPad + 3.0f * (kBtn + 10.0f)) {
            g.setColor(themeName().empty() ? c_text.withAlpha(0.8f) : c_text);   // tema: textDim cheio
            drawTextCY(g, t, kPad + ww - tw - 2.0f, tbY + 23.0f, tw + 4.0f, 8.0f);
        }
    }

    // Draws the bar into a w x barH image (only when something in it changes) and hands it to the file thread
    void renderBar(int w, int barH) {
        if (barH <= 0 || w <= 0) {
            std::lock_guard<std::mutex> lk(display.m);
            if (display.barH != 0) { display.barH = 0; display.bar.clear(); ++display.rev; }
            return;
        }
        char key[200];
        std::snprintf(key, sizeof key, "%d %d %d %d %d %d %s %s %s %s", w, barH, width(), static_cast<int>(playing),
                      static_cast<int>(loop),
                      static_cast<int>(durationSec() > 0 ? positionSec() / durationSec() * w * 2 : 0),
                      timeText().c_str(), c_head.toHex().c_str(), c_play.toHex().c_str(), c_pause.toHex().c_str());
        if (bar_state == key) return;
        bar_state = key;
        gramsci::RasterSurface surf;
        surf.resize(w, barH);
        {
            gramsci::Graphics g(&surf, this, 1, nullptr);
            g.scale(static_cast<float>(w) / static_cast<float>(width()), static_cast<float>(barH) / kTransportH);
            g.setColor(c_bg);
            g.fillRect(0.0f, 0.0f, static_cast<float>(width()), kTransportH);
            drawTransport(g, 0.0f);
        }
        std::vector<uint8_t> px = surf.pixels();
        for (size_t i = 0; i + 3 < px.size(); i += 4) { std::swap(px[i], px[i + 2]); px[i + 3] = 255; }
        std::lock_guard<std::mutex> lk(display.m);
        const bool resized = display.barH != barH;
        display.bar = std::move(px);
        display.barH = barH;
        ++display.barRev;
        if (resized) ++display.rev;
    }

    // Delivers the image composed by the file thread
    void updateScreen() {
        const bool plugdata = isPlugDataBackend();
        { static int n = 0; if (n++ % 120 == 0) gramsci::debugLog("movie updateScreen plugdata=%d pic=%d seq=%llu ready=%d", plugdata ? 1 : 0, pic.active() ? 1 : 0, (unsigned long long)(media ? media->picSeq.load() : 0), media ? 1 : 0); }
        const bool visible = !plugdata && canvas() && glist_isvisible(canvas()) && gobj_shouldvis(&hdr.pd.te_g, canvas());
        int tw = pictureWidth(), th = pictureHeight();      // Pd Vanilla: follows the zoom of the window
        if (plugdata) gramsci::plugdataTextureSize(&hdr.pd.te_g, &tw, &th);
        {
            std::lock_guard<std::mutex> lk(display.m);
            if (display.vanilla != visible || display.w != tw || display.h != th) {
                display.vanilla = visible; display.w = tw; display.h = th;
                ++display.rev;
            }
        }
        renderBar(tw, transport ? static_cast<int>(std::lround(kTransportH * th / std::max(1, height()))) : 0);
        if (refresh_at >= 0 && clock_gettimesince(refresh_at) > 120.0) { refresh_at = -1.0; touchDisplay(); }
        const uint64_t seq = media->picSeq.load(std::memory_order_acquire);
        if (!plugdata) {
            if (visible) pollExternalFrameOnMainThread();
            return;
        }
        if (seq == 0 || seq == uploaded_seq) return;
        if (pic.active()) {              // PlugData: the image goes to the [pic]
            std::vector<uint8_t> frame;
            int pw = 0, ph = 0;
            {
                std::lock_guard<std::mutex> lk(media->picMutex);
                frame = media->picture.bgra;
                pw = media->picture.w; ph = media->picture.h;
            }
            sendPicture(pic, frame.data(), pw, ph);
            uploaded_seq = seq;
            return;
        }
        bool ok = false;
        if (gramsci::plugdataGpuEnabled()) {
            std::lock_guard<std::mutex> lk(media->picMutex);
            const Picture& p = media->picture;
            ok = gramsci::plugdataUploadBGRA(&hdr.pd.te_g, p.bgra.data(), p.w, p.h);
        }
        if (ok) uploaded_seq = seq;
        if (ok != gpu_active) { gpu_active = ok; repaint(gramsci::LAYER_ALL); }
        else if (!ok && seq != drawn_seq) { drawn_seq = seq; repaint(gramsci::LAYER_MAIN); }
        if (!ok && !gramsci::plugdataGpuEnabled()) uploaded_seq = seq;
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        if (pic.active()) return;     // the [pic] behind shows the image
        if (gpu_active) {            // a textura cobre as camadas vetoriais
            // PlugData 0.9.4+: a repaint may come from a new graphics component, which needs the picture again
            if (gramsci::isPlugDataLuaHost()) uploaded_seq = 0;
            return;
        }
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const float VH = std::max(1.0f, barTop());
        g.setColor(c_bg);
        g.fillRect(0, 0, W, H);
        if (media && ready()) {
            std::lock_guard<std::mutex> lk(media->picMutex);
            const Picture& p = media->picture;
            if (p.w > 0 && p.h > 0) {
                if (g.isRaster()) {              // the image already carries the bar
                    if (p.w == pictureWidth() && p.h == pictureHeight()) {
                        std::vector<uint8_t> rgba(p.bgra);
                        for (size_t i = 0; i + 3 < rgba.size(); i += 4) std::swap(rgba[i], rgba[i + 2]);
                        g.blitRGBA(rgba.data(), p.w, p.h, 0.0f, 0.0f, true);
                        return;
                    }
                } else {                         // PlugData without a texture: block preview
                    // Density by object size (GRAMSCI_MOVIE_CELLS = blocks, default 6000): area average of the image
                    // into columns x rows, and neighbors of the same color in a row become a single rectangle
                    static const int budget = [] {
                        const char* e = std::getenv("GRAMSCI_MOVIE_CELLS");
                        return std::clamp(e ? std::atoi(e) : 6000, 500, 60000);
                    }();
                    const float cell = std::max(2.0f, std::ceil(std::sqrt(W * VH / static_cast<float>(budget))));
                    const int cols = std::max(8, static_cast<int>(W / cell));
                    const int rows = std::max(4, static_cast<int>(VH / cell));
                    const int srcH = std::clamp(static_cast<int>(std::lround(p.h * (VH / H))), 1, p.h);
                    std::vector<uint8_t> small(static_cast<size_t>(cols) * static_cast<size_t>(rows) * 4u);
                    if (gr_movie::scale(p.bgra.data(), p.w, srcH, static_cast<size_t>(p.w) * 4u, small.data(), cols, rows,
                                        static_cast<size_t>(cols) * 4u)) {
                        const float cw = W / static_cast<float>(cols), chh = VH / static_cast<float>(rows);
                        auto key = [&](const uint8_t* q) { return (q[0] >> 3) | ((q[1] >> 3) << 5) | ((q[2] >> 3) << 10); };
                        for (int r = 0; r < rows; ++r) {
                            const uint8_t* row = &small[static_cast<size_t>(r) * static_cast<size_t>(cols) * 4u];
                            for (int c = 0; c < cols;) {
                                int e = c + 1;
                                const int k = key(row + static_cast<size_t>(c) * 4u);
                                while (e < cols && key(row + static_cast<size_t>(e) * 4u) == k) ++e;
                                const uint8_t* q = row + static_cast<size_t>(c) * 4u;
                                g.setColor(gramsci::Color(q[2], q[1], q[0]));
                                g.fillRect(static_cast<float>(c) * cw, static_cast<float>(r) * chh,
                                           static_cast<float>(e - c) * cw + 0.5f, chh + 0.5f);
                                c = e;
                            }
                        }
                    }
                    if (transport) drawTransport(g, barTop());
                    return;
                }
            }
        }
        const float fs = 8.5f;
        drawObjectName(g, "gr.movie~", 6.0f, VH * 0.5f - 8.0f, fs, c_title, c_bg);
        g.setColor(c_status);
        drawTextCY(g, status, 6.0f, VH * 0.5f + 8.0f, W - 12.0f, fs);
        if (transport) drawTransport(g, barTop());
    }

    // ------------------------------------------------------------------ mouse
    void scrubTo(float x) {
        seekSeconds(std::clamp((x - kPad) / trackWidth(), 0.0f, 1.0f) * durationSec());
    }

    void pressButton(Btn id) {
        if (id == BtnPlay) {
            if (playing) playing = false;
            else play();
        } else if (id == BtnStop) {
            playing = false;
            seekSeconds(0.0);
        } else {
            loop_req = loop ? 0 : 1;
            setLoop(loop_req == 1);
        }
        repaint(gramsci::LAYER_MAIN);
    }

    void mousePressed(float x, float y, int, int) {
        if (!ready()) return;
        if (transport && y >= barTop()) {
            for (const auto& b : buttons(barTop())) {
                if (x >= b.x - 3.0f && x <= b.x + b.s + 3.0f && y >= b.y - 2.0f && y <= b.y + b.s + 2.0f) {
                    pressButton(b.id);
                    return;
                }
            }
            if (y < barTop() + 15.0f) {      // track row: click or drag seeks
                scrubbing = true;
                scrubTo(x);
            }
            return;
        }
        pressButton(BtnPlay);                // click on the image: play or pause
    }

    void mouseDragged(float x, float, float, float, int) {
        if (scrubbing) scrubTo(x);
    }

    void mouseReleased(float, float, int) { scrubbing = false; }

    void setTransport(bool on) {
        if (on == transport) return;
        transport = on;
        bar_state.clear();
        if (!restoringState()) {
            // the bar comes in or goes out at the bottom: the image keeps its size
            setSize(static_cast<float>(width()), static_cast<float>(height()) + (on ? kTransportH : -kTransportH));
            onResized(width(), height());
        }
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { play(); }

    void onFloat(int, float f) {
        if (f != 0.0f) play();
        else playing = false;
    }

    void onSymbol(int, t_symbol* s) {
        if (s && s->s_name[0]) openFile(s->s_name);
    }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        if (!s) return;
        const std::string sel = s->s_name;
        const float f = argc > 0 ? atom_getfloat(&argv[0]) : 0.0f;

        if (sel == "open" || sel == "read") {
            std::string name;                       // joins paths with spaces
            for (int i = 0; i < argc; ++i) {
                char buf[MAXPDSTRING];
                if (argv[i].a_type == A_SYMBOL) std::snprintf(buf, sizeof buf, "%s", argv[i].a_w.w_symbol->s_name);
                else atom_string(&argv[i], buf, sizeof buf);
                if (i) name += " ";
                name += buf;
            }
            if (!name.empty()) openFile(name);
        } else if (sel == "close") {
            closeFile();
        } else if (sel == "play") {
            play();
        } else if (sel == "pause") {
            if (argc > 0 && f == 0.0f) play();
            else playing = false;
        } else if (sel == "stop") {
            playing = false;
            seekSeconds(0.0);
        } else if (sel == "seek" && argc > 0) {
            seekSeconds(f);
        } else if (sel == "pos" && argc > 0) {
            seekSeconds(std::clamp(f, 0.0f, 1.0f) * durationSec());
        } else if (sel == "getpos") {
            sendPosition();
        } else if (sel == "info") {
            sendLoaded();
        } else if (sel == "native") {
            if (ready() && media->info.width > 0) {
                setSize(static_cast<float>(media->info.width),
                        static_cast<float>(media->info.height) + (transport ? kTransportH : 0.0f));
                onResized(width(), height());
            }
        } else if (sel == "size" && argc >= 2) {
            setSize(f, atom_getfloat(&argv[1]));
            onResized(width(), height());
        } else if (sel == "transport" && argc == 0) {
            setTransport(true);
        } else if (argc > 0) {
            setParam(sel, argc, argv);
        }
    }

    // Parameters common to the messages and the properties panel
    void setParam(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "pic") {
            const std::string v = gramsci::atomsToText(argc, argv);
            if (v != pic.attr) { pic.set(v); uploaded_seq = 0; repaint(gramsci::LAYER_ALL); }
            return;
        }
        if (argc < 1) return;
        const float f = atom_getfloat(&argv[0]);
        if (sel == "loop") {
            loop_req = f != 0.0f ? 1 : 0;
            setLoop(f != 0.0f);
        } else if (sel == "autoplay") {
            autoplay = f != 0.0f;
        } else if (sel == "speed") {
            setSpeed(f);
        } else if (sel == "volume") {
            volume = std::max(0.0f, f);
        } else if (sel == "report") {
            report_ms = std::max(0.0f, f);
        } else if (sel == "channels") {
            channels_req = std::clamp(static_cast<int>(f), 0, kMaxChannels);
            if (wantedChannels() != dsp_ch) canvas_update_dsp();
        } else if (sel == "mode") {
            std::lock_guard<std::mutex> lk(display.m);
            if (argv[0].a_type == A_SYMBOL) display.mode = modeIndex(argv[0].a_w.w_symbol->s_name, display.mode);
            else display.mode = std::clamp(static_cast<int>(f), 0, 2);
            ++display.rev;
        } else if (sel == "transport") {
            setTransport(f != 0.0f);
        } else if (sel == "fps") {
            std::lock_guard<std::mutex> lk(display.m);
            display.fps = std::clamp(f, 1.0f, 60.0f);
        } else if (sel == "bgcolor") {
            setBackground(gramsci::Color::fromParam(argc, argv, c_bg));
            repaint(gramsci::LAYER_MAIN);
        } else if (sel == "headcolor") {
            c_head = gramsci::Color::fromParam(argc, argv, c_head);
            repaint(gramsci::LAYER_MAIN);
        }
    }

    // ------------------------------------------------------------------ saved with the patch

    void saveState(StateWriter& w) {
        if (opened_name.empty()) { w.msg("close"); return; }
        w.msg("open", Atoms().s(opened_name));
        if (loop_req >= 0) w.msg("loop", {static_cast<float>(loop_req)});
    }
    // presets: the file and the loop; the movie that is already open keeps playing
    void savePreset(StateWriter& w) {
        if (!opened_name.empty()) saveState(w);
    }
    void applyPreset(const char* s, int argc, t_atom* argv) {
        if (std::string(s) == "open" && argc >= 1 && gramsci::atomsToText(argc, argv) == opened_name) return;
        onAnything(0, gensym(s), argc, argv);
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Playback");
        b.addBool("Autoplay on open", "autoplay", autoplay);
        b.addBool("Loop", "loop", ready() ? loop : loop_req == 1);
        b.addFloat("Speed (negative = reverse)", "speed", speed, -kMaxSpeed, kMaxSpeed);
        b.addFloat("Volume", "volume", volume, 0.0f, 16.0f);
        b.addInt("Channels (0 = file)", "channels", channels_req, 0, kMaxChannels);
        b.addFloat("Report position (ms)", "report", report_ms, 0.0f, 60000.0f);

        b.section("Display");
        themeProperty(b);
        b.addCombo("Scaling", "mode", display.mode, {"fit", "fill", "stretch"});
        b.addBool("Transport bar", "transport", transport);
        b.addInt("Frames per second", "fps", static_cast<int>(display.fps), 1, 60);
        b.addColor("Background", "bgcolor", c_bg.toHex().c_str());
        b.addColor("Playhead", "headcolor", c_head.toHex().c_str());

        b.section("plugdata");
        b.addText("pic receive name", "pic", pic.attr.c_str());
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method || (argc < 1 && std::strcmp(method, "pic") != 0)) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }
};

extern "C" void setup_gr0x2emovie_tilde(void) {
    GrMovie::registerClass("gr.movie~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2emovie0x7e(void) {
    setup_gr0x2emovie_tilde();
}
