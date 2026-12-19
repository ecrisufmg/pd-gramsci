/**
 * @file gr_movie_linux.cpp
 * @brief Linux implementation of gr_movie.h (FFmpeg libraries, loaded at run time)
 *
 * The same formats as on the other platforms: mp4, m4v and mov (one reader per track) and gif.
 * The rotation comes from the matrix in the file itself.
 */
#include "gr_movie.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace gr_movie {

namespace {

// ------------------------------------------------------------------ FFmpeg libraries
// Loaded at run time, each one looking up symbols in its own dependencies first (RTLD_DEEPBIND).
// PlugData exports an FFmpeg of its own, of another version: linked the usual way, the calls (those of
// this file and those between the libraries) would land in it.
#define GR_FF_UTIL(X) \
    X(av_channel_layout_compare) X(av_channel_layout_copy) X(av_channel_layout_uninit) \
    X(av_display_rotation_get) X(av_frame_alloc) X(av_frame_free) X(av_frame_move_ref) X(av_frame_unref) \
    X(av_free) X(av_malloc)
#define GR_FF_CODEC(X) \
    X(avcodec_alloc_context3) X(avcodec_find_decoder) X(avcodec_flush_buffers) X(avcodec_free_context) \
    X(avcodec_open2) X(avcodec_parameters_to_context) X(avcodec_receive_frame) X(avcodec_send_packet) \
    X(av_packet_alloc) X(av_packet_free) X(av_packet_side_data_get) X(av_packet_unref)
#define GR_FF_FORMAT(X) \
    X(avformat_close_input) X(avformat_find_stream_info) X(avformat_open_input) X(av_guess_frame_rate) \
    X(av_read_frame) X(av_seek_frame)
#define GR_FF_RESAMPLE(X) \
    X(swr_alloc_set_opts2) X(swr_convert) X(swr_free) X(swr_get_out_samples) X(swr_init)
#define GR_FF_SCALE(X) \
    X(sws_freeContext) X(sws_getCachedContext) X(sws_getCoefficients) X(sws_scale) \
    X(sws_setColorspaceDetails)

struct Api {
#define GR_FF_FIELD(name) decltype(&::name) name = nullptr;
    GR_FF_UTIL(GR_FF_FIELD)
    GR_FF_CODEC(GR_FF_FIELD)
    GR_FF_FORMAT(GR_FF_FIELD)
    GR_FF_RESAMPLE(GR_FF_FIELD)
    GR_FF_SCALE(GR_FF_FIELD)
#undef GR_FF_FIELD
};
Api api;

#if defined(__SANITIZE_ADDRESS__)
constexpr int kDeepBind = 0;                  // AddressSanitizer does not accept RTLD_DEEPBIND (tests only)
#else
constexpr int kDeepBind = RTLD_DEEPBIND;
#endif

#define GR_STR2(x) #x
#define GR_STR(x) GR_STR2(x)

// Once per process; false (with the message) if a library or function is missing
bool loadFfmpeg(std::string& error) {
    static std::once_flag once;
    static std::string failure;
    std::call_once(once, [] {
        auto openLib = [](const char* name) -> void* {
            void* h = dlopen(name, RTLD_NOW | RTLD_LOCAL | kDeepBind);
            if (!h && failure.empty()) failure = std::string("FFmpeg library not found: ") + name;
            return h;
        };
#define GR_FF_LOAD(name)                                                                  \
    api.name = reinterpret_cast<decltype(&::name)>(dlsym(handle, #name));                 \
    if (!api.name && failure.empty()) failure = "FFmpeg function not found: " #name;
#define GR_FF_LIBRARY(file, version, list)                                                \
    if (void* handle = openLib("lib" file ".so." GR_STR(version))) { list(GR_FF_LOAD) }
        // in dependency order
        GR_FF_LIBRARY("avutil", LIBAVUTIL_VERSION_MAJOR, GR_FF_UTIL)
        GR_FF_LIBRARY("swresample", LIBSWRESAMPLE_VERSION_MAJOR, GR_FF_RESAMPLE)
        GR_FF_LIBRARY("swscale", LIBSWSCALE_VERSION_MAJOR, GR_FF_SCALE)
        GR_FF_LIBRARY("avcodec", LIBAVCODEC_VERSION_MAJOR, GR_FF_CODEC)
        GR_FF_LIBRARY("avformat", LIBAVFORMAT_VERSION_MAJOR, GR_FF_FORMAT)
#undef GR_FF_LIBRARY
#undef GR_FF_LOAD
    });
    error = failure;
    return failure.empty();
}

constexpr size_t kPad = 64;   // slack that swscale may read or write past the line

// Aligned lines with slack, as swscale expects
struct Pixels {
    uint8_t* data = nullptr;
    size_t stride = 0;
    Pixels(int w, int h) : stride((static_cast<size_t>(w) * 4u + kPad - 1) / kPad * kPad) {
        data = static_cast<uint8_t*>(api.av_malloc(stride * static_cast<size_t>(h) + kPad));
    }
    ~Pixels() { api.av_free(data); }
    Pixels(const Pixels&) = delete;
    Pixels& operator=(const Pixels&) = delete;
};

// ------------------------------------------------------------------ one track of a file
struct Track {
    AVFormatContext* fmt = nullptr;
    AVCodecContext* dec = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    AVStream* stream = nullptr;
    bool draining = false;

    Track() = default;
    Track(const Track&) = delete;
    Track& operator=(const Track&) = delete;
    ~Track() { close(); }

    void close() {
        api.avcodec_free_context(&dec);
        api.avformat_close_input(&fmt);
        api.av_packet_free(&packet);
        api.av_frame_free(&frame);
        stream = nullptr;
        draining = false;
    }

    // False if the file does not open or has no track of the requested type; `codecFailed` tells a
    // missing decoder apart
    bool open(const std::string& path, AVMediaType type, bool* codecFailed = nullptr) {
        close();
        // "file:" keeps a name with ':' from being read as a protocol
        if (api.avformat_open_input(&fmt, ("file:" + path).c_str(), nullptr, nullptr) < 0) return false;
        if (api.avformat_find_stream_info(fmt, nullptr) < 0) return false;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            AVStream* s = fmt->streams[i];
            if (!stream && s->codecpar->codec_type == type && !(s->disposition & AV_DISPOSITION_ATTACHED_PIC)) stream = s;
            else s->discard = AVDISCARD_ALL;
        }
        if (!stream) return false;
        const AVCodec* codec = api.avcodec_find_decoder(stream->codecpar->codec_id);
        if (codec) dec = api.avcodec_alloc_context3(codec);
        if (dec && api.avcodec_parameters_to_context(dec, stream->codecpar) >= 0) {
            dec->pkt_timebase = stream->time_base;
            dec->thread_count = 0;
            if (api.avcodec_open2(dec, codec, nullptr) >= 0) {
                packet = api.av_packet_alloc();
                frame = api.av_frame_alloc();
                return packet && frame;
            }
        }
        if (codecFailed) *codecFailed = true;
        return false;
    }

    // Next decoded frame in `frame`; false at the end
    bool read() {
        for (;;) {
            const int got = api.avcodec_receive_frame(dec, frame);
            if (got == 0) return true;
            if (got != AVERROR(EAGAIN) || draining) return false;
            if (api.av_read_frame(fmt, packet) < 0) {
                api.avcodec_send_packet(dec, nullptr);     // end of file: flushes the decoder
                draining = true;
                continue;
            }
            int sent = 0;
            if (packet->stream_index == stream->index) sent = api.avcodec_send_packet(dec, packet);
            api.av_packet_unref(packet);
            if (sent < 0 && sent != AVERROR_INVALIDDATA) return false;
        }
    }

    // Seconds from the beginning of the file to the frame in `frame`
    double origin() const {
        return fmt->start_time != AV_NOPTS_VALUE && fmt->start_time > 0 ? static_cast<double>(fmt->start_time) / AV_TIME_BASE : 0.0;
    }
    bool time(double& seconds) const {
        const int64_t ts = frame->best_effort_timestamp;
        if (ts == AV_NOPTS_VALUE) return false;
        seconds = static_cast<double>(ts) * av_q2d(stream->time_base) - origin();
        return true;
    }

    bool seek(double seconds) {
        const int64_t ts = static_cast<int64_t>(std::floor((seconds + origin()) / av_q2d(stream->time_base)));
        bool ok = api.av_seek_frame(fmt, stream->index, ts, AVSEEK_FLAG_BACKWARD) >= 0;
        if (!ok) ok = api.av_seek_frame(fmt, stream->index, 0, AVSEEK_FLAG_BACKWARD) >= 0;
        api.avcodec_flush_buffers(dec);
        draining = false;
        return ok;
    }
};

// Old "full range" formats: swscale wants the equivalent one and the range apart
AVPixelFormat plainFormat(int format, bool& fullRange) {
    switch (format) {
    case AV_PIX_FMT_YUVJ420P: fullRange = true; return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_YUVJ422P: fullRange = true; return AV_PIX_FMT_YUV422P;
    case AV_PIX_FMT_YUVJ444P: fullRange = true; return AV_PIX_FMT_YUV444P;
    case AV_PIX_FMT_YUVJ440P: fullRange = true; return AV_PIX_FMT_YUV440P;
    default: return static_cast<AVPixelFormat>(format);
    }
}

// Decoded frame -> BGRA of w x h
bool toBgra(const AVFrame* f, SwsContext*& sws, uint8_t* dst, size_t dstStride, int w, int h) {
    bool fullRange = f->color_range == AVCOL_RANGE_JPEG;
    const AVPixelFormat format = plainFormat(f->format, fullRange);
    sws = api.sws_getCachedContext(sws, f->width, f->height, format, w, h, AV_PIX_FMT_BGRA,
                               SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND, nullptr, nullptr, nullptr);
    if (!sws) return false;
    int space = f->colorspace;
    if (space == AVCOL_SPC_UNSPECIFIED) space = f->height >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601;
    // fails (with no effect) when the source is already RGB
    api.sws_setColorspaceDetails(sws, api.sws_getCoefficients(space), fullRange ? 1 : 0, api.sws_getCoefficients(SWS_CS_DEFAULT), 1,
                             0, 1 << 16, 1 << 16);
    uint8_t* out[4] = {dst, nullptr, nullptr, nullptr};
    int outStride[4] = {static_cast<int>(dstStride), 0, 0, 0};
    return api.sws_scale(sws, f->data, f->linesize, 0, f->height, out, outStride) == h;
}

// Clockwise quarter turns (0..3), from the display matrix of the track
int streamRotation(const AVStream* s) {
    const AVPacketSideData* d = api.av_packet_side_data_get(s->codecpar->coded_side_data, s->codecpar->nb_coded_side_data,
                                                        AV_PKT_DATA_DISPLAYMATRIX);
    if (!d || d->size < 9 * sizeof(int32_t)) return 0;
    const double ccw = api.av_display_rotation_get(reinterpret_cast<const int32_t*>(d->data));   // anti-horario
    if (std::isnan(ccw)) return 0;
    const int quarter = static_cast<int>(std::lround(-ccw / 90.0));
    return ((quarter % 4) + 4) % 4;
}

// ------------------------------------------------------------------ mp4, m4v, mov
class FfSource : public Source {
public:
    ~FfSource() override {
        api.sws_freeContext(sws_);
        api.swr_free(&swr_);
        api.av_channel_layout_uninit(&inLayout_);
        api.av_channel_layout_uninit(&outLayout_);
        api.av_frame_free(&skipped_);
    }

    bool load(const std::string& path, std::string& error) {
        bool videoCodecFailed = false, audioCodecFailed = false;
        hasVideo_ = video_.open(path, AVMEDIA_TYPE_VIDEO, &videoCodecFailed);
        const AVFormatContext* any = video_.fmt;
        if (!any) { error = "cannot read file"; return false; }
        if (!std::strstr(any->iformat->name, "mov")) { error = "unsupported format (use mp4, mov, m4v or gif)"; return false; }
        if (videoCodecFailed) { error = "video codec not supported"; return false; }
        hasAudio_ = audio_.open(path, AVMEDIA_TYPE_AUDIO, &audioCodecFailed);
        if (audioCodecFailed) { error = "audio codec not supported"; return false; }
        if (!hasVideo_ && !hasAudio_) { error = "no readable video or audio track"; return false; }
        const AVFormatContext* fmt = hasVideo_ ? video_.fmt : audio_.fmt;
        info.duration = fmt->duration > 0 ? static_cast<double>(fmt->duration) / AV_TIME_BASE : 0.0;
        if (!(info.duration > 0.0)) { error = "unknown duration"; return false; }

        if (hasVideo_) {
            srcW_ = video_.stream->codecpar->width;
            srcH_ = video_.stream->codecpar->height;
            if (srcW_ <= 0 || srcH_ <= 0) { error = "video codec not supported"; return false; }
            rotation_ = streamRotation(video_.stream);
            info.width = (rotation_ & 1) ? srcH_ : srcW_;
            info.height = (rotation_ & 1) ? srcW_ : srcH_;
            const AVRational rate = api.av_guess_frame_rate(video_.fmt, video_.stream, nullptr);
            info.fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0.0;
            skipped_ = api.av_frame_alloc();
            Frame probe;
            if (!seekVideo(0.0) || !nextVideo(probe)) { error = "video codec not supported"; return false; }
        } else {
            video_.close();
        }
        if (hasAudio_) {
            // channels and rate of what comes out of the decoder (in HE-AAC they differ from the declared ones)
            if (!audio_.read()) { error = "audio codec not supported"; return false; }
            info.channels = audio_.frame->ch_layout.nb_channels;
            info.sampleRate = audio_.frame->sample_rate;
            if (info.channels <= 0 || info.sampleRate <= 0 ||
                api.av_channel_layout_copy(&outLayout_, &audio_.frame->ch_layout) < 0) { error = "unknown audio format"; return false; }
            std::vector<float> probe;
            if (!seekAudio(0.0) || readAudio(probe) == 0) { error = "audio codec not supported"; return false; }
        }
        return (!hasVideo_ || seekVideo(0.0)) && (!hasAudio_ || seekAudio(0.0));
    }

    bool seekVideo(double seconds) override {
        if (!hasVideo_) return false;
        videoTarget_ = std::max(0.0, seconds);
        api.av_frame_unref(skipped_);
        return video_.seek(videoTarget_);
    }

    bool nextVideo(Frame& out) override {
        if (!hasVideo_) return false;
        const double step = info.fps > 0 ? 1.0 / info.fps : 1.0 / 30.0;
        while (video_.read()) {
            double pts = 0.0;
            if (!video_.time(pts)) pts = videoNext_;
            double dur = static_cast<double>(video_.frame->duration) * av_q2d(video_.stream->time_base);
            if (!(dur > 0.0)) dur = step;
            videoNext_ = pts + dur;
            // after a seek the decoder starts at the previous key frame
            if (pts + dur <= videoTarget_ + 1e-6) {
                api.av_frame_unref(skipped_);
                api.av_frame_move_ref(skipped_, video_.frame);
                skippedPts_ = pts;
                skippedDur_ = dur;
                continue;
            }
            api.av_frame_unref(skipped_);
            const bool ok = copyFrame(video_.frame, out);
            api.av_frame_unref(video_.frame);
            out.pts = pts;
            out.duration = dur;
            return ok;
        }
        // seek past the last frame: it stays visible
        if (skipped_->buf[0] && copyFrame(skipped_, out)) {
            api.av_frame_unref(skipped_);
            out.pts = skippedPts_;
            out.duration = skippedDur_;
            return true;
        }
        return false;
    }

    bool seekAudio(double seconds) override {
        if (!hasAudio_) return false;
        const double t = std::max(0.0, seconds);
        audioTarget_ = std::llround(t * info.sampleRate);
        audioTrim_ = true;
        silence_ = 0;
        held_.clear();
        // pre-roll: the decoders (AAC, Opus) need earlier frames; readAudio() discards
        // up to the requested time
        api.swr_free(&swr_);
        return audio_.seek(t - 0.1);
    }

    size_t readAudio(std::vector<float>& out) override {
        if (!hasAudio_ || info.channels <= 0) return 0;
        const size_t ch = static_cast<size_t>(info.channels);
        for (;;) {
            if (silence_ > 0) {                     // the track starts after the requested time
                const size_t n = static_cast<size_t>(std::min<int64_t>(silence_, 4096));
                out.insert(out.end(), n * ch, 0.0f);
                silence_ -= static_cast<int64_t>(n);
                return n;
            }
            if (!held_.empty()) {
                const size_t n = held_.size() / ch;
                out.insert(out.end(), held_.begin(), held_.end());
                held_.clear();
                return n;
            }
            if (!audio_.read()) return 0;
            double pts = 0.0;
            const bool timed = audio_.time(pts);
            std::vector<float> data;
            const bool converted = convertAudio(audio_.frame, data);
            api.av_frame_unref(audio_.frame);
            if (!converted) return 0;
            const int64_t n = static_cast<int64_t>(data.size() / ch);
            if (n == 0) continue;
            if (audioTrim_) {
                const int64_t start = timed ? std::llround(pts * info.sampleRate) : audioTarget_;
                if (start + n <= audioTarget_) continue;      // entirely before the requested point
                audioTrim_ = false;
                if (start < audioTarget_) data.erase(data.begin(), data.begin() + static_cast<ptrdiff_t>((audioTarget_ - start) * info.channels));
                else silence_ = std::min<int64_t>(start - audioTarget_, std::llround(info.duration * info.sampleRate));
            }
            held_.swap(data);
        }
    }

private:
    // To interleaved float, at the rate and channel count announced in `info`
    bool convertAudio(const AVFrame* f, std::vector<float>& out) {
        if (!swr_ || f->format != inFormat_ || f->sample_rate != inRate_ ||
            api.av_channel_layout_compare(&f->ch_layout, &inLayout_) != 0) {
            api.swr_free(&swr_);
            inFormat_ = f->format;
            inRate_ = f->sample_rate;
            if (api.av_channel_layout_copy(&inLayout_, &f->ch_layout) < 0) return false;
            if (api.swr_alloc_set_opts2(&swr_, &outLayout_, AV_SAMPLE_FMT_FLT, static_cast<int>(info.sampleRate), &inLayout_,
                                    static_cast<AVSampleFormat>(inFormat_), inRate_, 0, nullptr) < 0 || api.swr_init(swr_) < 0) {
                api.swr_free(&swr_);
                return false;
            }
        }
        const int room = api.swr_get_out_samples(swr_, f->nb_samples);
        if (room < 0) return false;
        out.resize(static_cast<size_t>(room) * static_cast<size_t>(info.channels));
        if (room == 0) return true;
        uint8_t* dst = reinterpret_cast<uint8_t*>(out.data());
        const int n = api.swr_convert(swr_, &dst, room, const_cast<const uint8_t**>(f->extended_data), f->nb_samples);
        if (n < 0) return false;
        out.resize(static_cast<size_t>(n) * static_cast<size_t>(info.channels));
        return true;
    }

    // BGRA top to bottom, with the rotation of the file
    bool copyFrame(const AVFrame* f, Frame& out) {
        auto px = std::make_shared<Pixels>(srcW_, srcH_);
        if (!px->data || !toBgra(f, sws_, px->data, px->stride, srcW_, srcH_)) return false;
        const int w = srcW_, h = srcH_;
        if (rotation_ == 0) {
            out.data = px->data; out.stride = px->stride; out.width = w; out.height = h;
            out.hold = px;
            return true;
        }
        const int rw = (rotation_ & 1) ? h : w, rh = (rotation_ & 1) ? w : h;
        auto rot = std::make_shared<Pixels>(rw, rh);
        if (!rot->data) return false;
        for (int y = 0; y < h; ++y) {
            const uint32_t* s = reinterpret_cast<const uint32_t*>(px->data + static_cast<size_t>(y) * px->stride);
            for (int x = 0; x < w; ++x) {
                int rx, ry;
                if (rotation_ == 1) { rx = h - 1 - y; ry = x; }            // 90 degrees, clockwise
                else if (rotation_ == 2) { rx = w - 1 - x; ry = h - 1 - y; }
                else { rx = y; ry = w - 1 - x; }                            // 270
                reinterpret_cast<uint32_t*>(rot->data + static_cast<size_t>(ry) * rot->stride)[rx] = s[x];
            }
        }
        out.data = rot->data; out.stride = rot->stride; out.width = rw; out.height = rh;
        out.hold = rot;
        return true;
    }

    Track video_, audio_;
    bool hasVideo_ = false, hasAudio_ = false;
    int srcW_ = 0, srcH_ = 0, rotation_ = 0;
    SwsContext* sws_ = nullptr;
    AVFrame* skipped_ = nullptr;
    double videoTarget_ = 0.0, videoNext_ = 0.0, skippedPts_ = 0.0, skippedDur_ = 0.0;
    SwrContext* swr_ = nullptr;
    AVChannelLayout inLayout_{}, outLayout_{};
    int inFormat_ = -1, inRate_ = 0;
    int64_t audioTarget_ = 0, silence_ = 0;
    bool audioTrim_ = false;
    std::vector<float> held_;
};

// ------------------------------------------------------------------ GIF
// The FFmpeg decoder composes the frames (disposal and transparency); reading is sequential,
// and going back means reopening the file.
class GifSource : public Source {
public:
    ~GifSource() override { api.sws_freeContext(sws_); }

    bool load(const std::string& path, std::string& error) {
        path_ = path;
        if (!track_.open(path_, AVMEDIA_TYPE_VIDEO)) { error = "cannot read GIF"; return false; }
        info.width = track_.stream->codecpar->width;
        info.height = track_.stream->codecpar->height;
        if (info.width <= 0 || info.height <= 0) { error = "invalid GIF size"; return false; }
        double t = 0.0;
        while (api.av_read_frame(track_.fmt, track_.packet) >= 0) {
            if (track_.packet->stream_index == track_.stream->index) {
                double d = static_cast<double>(track_.packet->duration) * av_q2d(track_.stream->time_base);
                if (d < 0.011) d = 0.1;       // as the browsers do
                start_.push_back(t);
                delay_.push_back(d);
                t += d;
            }
            api.av_packet_unref(track_.packet);
        }
        if (start_.empty()) { error = "cannot read GIF"; return false; }
        info.duration = t;
        info.fps = static_cast<double>(start_.size()) / t;
        info.still_loops = start_.size() > 1;
        return rewind();
    }

    bool seekVideo(double seconds) override {
        next_ = 0;
        while (next_ + 1 < start_.size() && start_[next_ + 1] <= seconds + 1e-6) ++next_;
        return true;
    }

    bool nextVideo(Frame& out) override {
        if (next_ >= start_.size()) return false;
        if (next_ + 1 < decoded_ && !rewind()) return false;
        while (decoded_ <= next_) {
            if (!track_.read()) return false;
            if (++decoded_ <= next_) continue;
            current_ = std::make_shared<Pixels>(info.width, info.height);
            if (!current_->data || !toBgra(track_.frame, sws_, current_->data, current_->stride, info.width, info.height))
                return false;
            // transparency composed over black
            for (int y = 0; y < info.height; ++y) {
                uint8_t* p = current_->data + static_cast<size_t>(y) * current_->stride;
                for (int x = 0; x < info.width; ++x, p += 4) {
                    if (p[3] != 255)
                        for (int c = 0; c < 3; ++c) p[c] = static_cast<uint8_t>(p[c] * p[3] / 255);
                    p[3] = 255;
                }
            }
        }
        if (!current_) return false;
        out.data = current_->data; out.stride = current_->stride;
        out.width = info.width; out.height = info.height;
        out.pts = start_[next_]; out.duration = delay_[next_];
        out.hold = current_;
        ++next_;
        return true;
    }

    bool seekAudio(double) override { return false; }
    size_t readAudio(std::vector<float>&) override { return 0; }

private:
    bool rewind() {
        decoded_ = 0;
        current_.reset();
        return track_.open(path_, AVMEDIA_TYPE_VIDEO);
    }

    std::string path_;
    Track track_;
    SwsContext* sws_ = nullptr;
    std::vector<double> start_, delay_;
    size_t next_ = 0, decoded_ = 0;
    std::shared_ptr<Pixels> current_;          // frame `decoded_ - 1`
};

}  // namespace

bool scale(const uint8_t* src, int sw, int sh, size_t srcStride,
           uint8_t* dst, int dw, int dh, size_t dstStride) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;
    if (sw == dw && sh == dh) {
        for (int y = 0; y < dh; ++y) std::memcpy(dst + y * dstStride, src + y * srcStride, static_cast<size_t>(dw) * 4);
        return true;
    }
    struct Cache {
        SwsContext* sws = nullptr;
        ~Cache() { api.sws_freeContext(sws); }
    };
    std::string error;
    if (!loadFfmpeg(error)) return false;
    thread_local Cache cache;
    // area ao reduzir, bilinear ao ampliar
    const int method = dw < sw || dh < sh ? SWS_AREA : SWS_BILINEAR;
    cache.sws = api.sws_getCachedContext(cache.sws, sw, sh, AV_PIX_FMT_BGRA, dw, dh, AV_PIX_FMT_BGRA,
                                     method | SWS_FULL_CHR_H_INT | SWS_FULL_CHR_H_INP | SWS_ACCURATE_RND,
                                     nullptr, nullptr, nullptr);
    if (!cache.sws) return false;
    // copies with slack: `src` and `dst` may be crops that end at the end of the memory block
    Pixels in(sw, sh), out(dw, dh);
    if (!in.data || !out.data) return false;
    for (int y = 0; y < sh; ++y) std::memcpy(in.data + y * in.stride, src + y * srcStride, static_cast<size_t>(sw) * 4);
    const uint8_t* inPlanes[4] = {in.data, nullptr, nullptr, nullptr};
    uint8_t* outPlanes[4] = {out.data, nullptr, nullptr, nullptr};
    const int inStride[4] = {static_cast<int>(in.stride), 0, 0, 0};
    const int outStride[4] = {static_cast<int>(out.stride), 0, 0, 0};
    if (api.sws_scale(cache.sws, inPlanes, inStride, 0, sh, outPlanes, outStride) != dh) return false;
    for (int y = 0; y < dh; ++y) std::memcpy(dst + y * dstStride, out.data + y * out.stride, static_cast<size_t>(dw) * 4);
    return true;
}

std::unique_ptr<Source> open(const std::string& path, std::string& error) {
    if (access(path.c_str(), R_OK) != 0) { error = "file not found"; return nullptr; }
    if (!loadFfmpeg(error)) return nullptr;
    unsigned char magic[12] = {0};
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        if (std::fread(magic, 1, sizeof magic, f) != sizeof magic) magic[0] = 0;
        std::fclose(f);
    }
    if (std::memcmp(magic, "GIF8", 4) == 0) {
        auto gif = std::make_unique<GifSource>();
        if (!gif->load(path, error)) return nullptr;
        return gif;
    }
    if (std::memcmp(magic, "RIFF", 4) == 0 && std::memcmp(magic + 8, "AVI ", 4) == 0) {
        error = "avi is not supported (use mp4, mov, m4v or gif)";
        return nullptr;
    }
    auto ff = std::make_unique<FfSource>();
    if (!ff->load(path, error)) return nullptr;
    return ff;
}

}  // namespace gr_movie
