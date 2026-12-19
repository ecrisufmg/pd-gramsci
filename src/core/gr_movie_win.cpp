/**
 * @file gr_movie_win.cpp
 * @brief Windows implementation of gr_movie.h (Media Foundation and WIC)
 *
 * Video and audio of mp4, m4v and mov through the Source Reader (one reader per track, like the
 * AVAssetReader on macOS); GIF through WIC, with frame composition and disposal. The video rotation
 * comes from the `tkhd` matrix of the file itself (the same one macOS reads into preferredTransform).
 */
#include "gr_movie.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace gr_movie {

namespace {

// ------------------------------------------------------------------ COM / Media Foundation
struct ThreadCom {
    bool ok = false;
    ThreadCom() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ok = SUCCEEDED(hr);   // S_FALSE: already initialized on this thread; RPC_E_CHANGED_MODE: carry on anyway
    }
    ~ThreadCom() { if (ok) CoUninitialize(); }
};

bool startMedia() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] { ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE)); });
    return ok;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    w.resize(static_cast<size_t>(n) - 1);
    for (wchar_t& c : w) if (c == L'/') c = L'\\';
    return w;
}

// ------------------------------------------------------------------ rotation (tkhd matrix of mp4/mov)
struct Reader {
    FILE* f;
    uint64_t size = 0;
    explicit Reader(FILE* file) : f(file) {
        _fseeki64(f, 0, SEEK_END);
        size = static_cast<uint64_t>(_ftelli64(f));
    }
    bool at(uint64_t pos, void* out, size_t n) {
        return _fseeki64(f, static_cast<__int64>(pos), SEEK_SET) == 0 && std::fread(out, 1, n, f) == n;
    }
    uint32_t u32(uint64_t pos) {
        uint8_t b[4] = {0, 0, 0, 0};
        if (!at(pos, b, 4)) return 0;
        return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
    }
};

struct Box { uint64_t start = 0, end = 0, body = 0; uint32_t type = 0; };

bool nextBox(Reader& r, uint64_t pos, uint64_t limit, Box& b) {
    if (pos + 8 > limit) return false;
    uint64_t sz = r.u32(pos);
    b.type = r.u32(pos + 4);
    b.start = pos;
    b.body = pos + 8;
    if (sz == 1) { sz = (uint64_t(r.u32(pos + 8)) << 32) | r.u32(pos + 12); b.body = pos + 16; }
    else if (sz == 0) sz = limit - pos;
    if (sz < 8 || pos + sz > limit) return false;
    b.end = pos + sz;
    return true;
}

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) | (uint32_t(uint8_t(c)) << 8) | uint8_t(d);
}

bool findChild(Reader& r, const Box& parent, uint32_t type, Box& out) {
    for (uint64_t p = parent.body; nextBox(r, p, parent.end, out); p = out.end)
        if (out.type == type) return true;
    return false;
}

// Clockwise quarter turns (0..3) of the first video track
int mp4Rotation(const std::string& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, widen(path).c_str(), L"rb") != 0 || !f) return 0;
    Reader r(f);
    int quarter = 0;
    Box top, moov;
    bool haveMoov = false;
    for (uint64_t p = 0; nextBox(r, p, r.size, top); p = top.end)
        if (top.type == fourcc('m', 'o', 'o', 'v')) { moov = top; haveMoov = true; break; }
    if (haveMoov) {
        Box trak;
        for (uint64_t p = moov.body; nextBox(r, p, moov.end, trak); p = trak.end) {
            if (trak.type != fourcc('t', 'r', 'a', 'k')) continue;
            Box mdia, hdlr, tkhd;
            if (!findChild(r, trak, fourcc('m', 'd', 'i', 'a'), mdia) ||
                !findChild(r, mdia, fourcc('h', 'd', 'l', 'r'), hdlr) ||
                r.u32(hdlr.body + 8) != fourcc('v', 'i', 'd', 'e') ||
                !findChild(r, trak, fourcc('t', 'k', 'h', 'd'), tkhd)) continue;
            const uint32_t version = r.u32(tkhd.body) >> 24;
            // version/flags (4), dates, track_ID, reserved, duration (20 or 32), reserved (8), layer, group, volume, reserved (8)
            const uint64_t m = tkhd.body + 4 + (version == 1 ? 32 : 20) + 8 + 8;
            const double a = static_cast<int32_t>(r.u32(m)) / 65536.0;
            const double b = static_cast<int32_t>(r.u32(m + 4)) / 65536.0;
            const double q = std::atan2(b, a) / (3.14159265358979323846 / 2.0);
            quarter = ((static_cast<int>(std::lround(q)) % 4) + 4) % 4;
            break;
        }
    }
    std::fclose(f);
    return quarter;
}

// ------------------------------------------------------------------ Media Foundation
class MfSource : public Source {
public:
    bool load(const std::string& path, std::string& error) {
        if (!startMedia()) { error = "Media Foundation not available"; return false; }
        path_ = widen(path);
        videoRd_ = makeReader(true);
        audioRd_ = makeReader(false);
        const bool hasV = videoRd_ && selectStream(videoRd_.Get(), MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        const bool hasA = audioRd_ && selectStream(audioRd_.Get(), MF_SOURCE_READER_FIRST_AUDIO_STREAM);
        if (!hasV && !hasA) { error = "no readable video or audio track"; return false; }

        ComPtr<IMFSourceReader> any = hasV ? videoRd_ : audioRd_;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(any->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv)) && pv.vt == VT_UI8)
            info.duration = static_cast<double>(pv.uhVal.QuadPart) / 1e7;
        PropVariantClear(&pv);
        if (!(info.duration > 0.0)) { error = "unknown duration"; return false; }

        if (hasV) {
            if (!configureVideo()) { error = "video codec not supported"; return false; }
            rotation_ = mp4Rotation(utf8(path_));
            if (rotation_ & 1) std::swap(info.width, info.height);
            Frame probe;
            if (!seekVideo(0.0) || !nextVideo(probe)) { error = "video codec not supported"; return false; }
        } else {
            videoRd_.Reset();
        }
        if (hasA) {
            if (!configureAudio()) { error = "unknown audio format"; return false; }
            std::vector<float> probe;
            if (!seekAudio(0.0) || readAudio(probe) == 0) { error = "audio codec not supported"; return false; }
        } else {
            audioRd_.Reset();
        }
        return (!videoRd_ || seekVideo(0.0)) && (!audioRd_ || seekAudio(0.0));
    }

    bool seekVideo(double seconds) override {
        if (!videoRd_) return false;
        videoTarget_ = std::max(0.0, seconds);
        videoEnded_ = false;
        return setPosition(videoRd_.Get(), videoTarget_);
    }

    bool nextVideo(Frame& out) override {
        if (!videoRd_ || videoEnded_) return false;
        for (;;) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            if (FAILED(videoRd_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample))) return false;
            if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) { videoEnded_ = true; return false; }
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) updateVideoGeometry();
            if (!sample) continue;
            LONGLONG dur100 = 0;
            sample->GetSampleDuration(&dur100);
            double dur = static_cast<double>(dur100) / 1e7;
            if (!(dur > 0.0)) dur = info.fps > 0 ? 1.0 / info.fps : 1.0 / 30.0;
            const double pts = static_cast<double>(ts) / 1e7;
            // after a seek the reader may return frames before the requested time
            if (pts + dur <= videoTarget_ + 1e-6) continue;
            if (!copyFrame(sample.Get(), out)) return false;
            out.pts = pts;
            out.duration = dur;
            return true;
        }
    }

    bool seekAudio(double seconds) override {
        if (!audioRd_) return false;
        audioTarget_ = std::max(0.0, seconds);
        audioTrim_ = true;
        audioEnded_ = false;
        // pre-roll: the decoder (AAC) needs earlier frames for the overlap; starts earlier and
        // readAudio() discards up to the requested time
        const double preRoll = 4096.0 / std::max(info.sampleRate, 8000.0);
        return setPosition(audioRd_.Get(), std::max(0.0, audioTarget_ - preRoll));
    }

    size_t readAudio(std::vector<float>& out) override {
        if (!audioRd_ || info.channels <= 0 || audioEnded_) return 0;
        for (;;) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            if (FAILED(audioRd_->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &sample))) return 0;
            if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) { audioEnded_ = true; return 0; }
            if (!sample) continue;
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return 0;
            BYTE* data = nullptr;
            DWORD cur = 0;
            if (FAILED(buf->Lock(&data, nullptr, &cur))) return 0;
            const size_t ch = static_cast<size_t>(info.channels);
            size_t frames = cur / (sizeof(float) * ch);
            size_t skip = 0;
            if (audioTrim_) {
                // the decoder starts at the audio frame before the requested one: discard the excess
                const double t0 = static_cast<double>(ts) / 1e7;
                if (t0 < audioTarget_) {
                    skip = static_cast<size_t>(std::llround((audioTarget_ - t0) * info.sampleRate));
                    skip = std::min(skip, frames);
                }
            }
            if (frames > skip) {
                audioTrim_ = false;
                const size_t at = out.size();
                const size_t n = frames - skip;
                out.resize(at + n * ch);
                std::memcpy(out.data() + at, data + skip * ch * sizeof(float), n * ch * sizeof(float));
                buf->Unlock();
                return n;
            }
            buf->Unlock();   // whole sample before the requested point: next one
        }
    }

private:
    static std::string utf8(const std::wstring& w) {
        if (w.empty()) return std::string();
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string s(static_cast<size_t>(std::max(n, 1)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
        s.resize(static_cast<size_t>(std::max(n, 1)) - 1);
        return s;
    }

    ComPtr<IMFSourceReader> makeReader(bool video) {
        ComPtr<IMFAttributes> attr;
        if (FAILED(MFCreateAttributes(&attr, 2))) return nullptr;
        if (video) attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        ComPtr<IMFSourceReader> rd;
        if (FAILED(MFCreateSourceReaderFromURL(path_.c_str(), attr.Get(), &rd))) return nullptr;
        return rd;
    }

    static bool selectStream(IMFSourceReader* rd, DWORD stream) {
        ComPtr<IMFMediaType> t;
        if (FAILED(rd->GetNativeMediaType(stream, 0, &t))) return false;
        rd->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        return SUCCEEDED(rd->SetStreamSelection(stream, TRUE));
    }

    static bool setPosition(IMFSourceReader* rd, double seconds) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_I8;
        pv.hVal.QuadPart = static_cast<LONGLONG>(seconds * 1e7);
        const HRESULT hr = rd->SetCurrentPosition(GUID_NULL, pv);
        PropVariantClear(&pv);
        return SUCCEEDED(hr);
    }

    bool configureVideo() {
        ComPtr<IMFMediaType> native;
        if (FAILED(videoRd_->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native))) return false;
        UINT32 num = 0, den = 0;
        if (SUCCEEDED(MFGetAttributeRatio(native.Get(), MF_MT_FRAME_RATE, &num, &den)) && den != 0)
            info.fps = static_cast<double>(num) / static_cast<double>(den);
        ComPtr<IMFMediaType> want;
        MFCreateMediaType(&want);
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        if (FAILED(videoRd_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want.Get()))) return false;
        videoRd_->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        return updateVideoGeometry() && info.width > 0 && info.height > 0;
    }

    bool updateVideoGeometry() {
        ComPtr<IMFMediaType> cur;
        if (FAILED(videoRd_->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur))) return false;
        UINT32 w = 0, h = 0;
        if (FAILED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h))) return false;
        srcW_ = static_cast<int>(w);
        srcH_ = static_cast<int>(h);
        LONG stride = 0;
        UINT32 s = 0;
        if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))) stride = static_cast<LONG>(s);
        else stride = -static_cast<LONG>(w) * 4;   // default RGB32: bottom to top
        bottomUp_ = stride < 0;
        info.width = srcW_;
        info.height = srcH_;
        if (rotation_ & 1) std::swap(info.width, info.height);
        return true;
    }

    bool configureAudio() {
        ComPtr<IMFMediaType> want;
        MFCreateMediaType(&want);
        want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        if (FAILED(audioRd_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, want.Get()))) return false;
        audioRd_->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
        ComPtr<IMFMediaType> cur;
        if (FAILED(audioRd_->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur))) return false;
        UINT32 ch = 0, rate = 0, bits = 0;
        cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
        if (ch == 0 || rate == 0 || bits != 32) return false;
        info.channels = static_cast<int>(ch);
        info.sampleRate = static_cast<double>(rate);
        return true;
    }

    // Copies the frame (RGB32 top to bottom, alpha 255) and applies the rotation of the file
    bool copyFrame(IMFSample* sample, Frame& out) {
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return false;
        const int w = srcW_, h = srcH_;
        BYTE* scan = nullptr;
        LONG pitch = 0;
        BYTE* linear = nullptr;
        DWORD linearLen = 0;
        ComPtr<IMF2DBuffer> b2;
        bool locked2d = false;
        if (SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->Lock2D(&scan, &pitch))) {
            locked2d = true;
        } else {
            if (FAILED(buf->Lock(&linear, nullptr, &linearLen))) return false;
            pitch = bottomUp_ ? -w * 4 : w * 4;
            scan = bottomUp_ ? linear + static_cast<size_t>(h - 1) * w * 4 : linear;
        }
        auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(w) * h * 4);
        uint8_t* dst = pixels->data();
        for (int y = 0; y < h; ++y) {
            const uint8_t* srcRow = scan + static_cast<ptrdiff_t>(y) * pitch;   // pitch < 0: walks up through memory
            uint8_t* d = dst + static_cast<size_t>(y) * w * 4;
            std::memcpy(d, srcRow, static_cast<size_t>(w) * 4);
            for (int x = 0; x < w; ++x) d[x * 4 + 3] = 255;
        }
        if (locked2d) b2->Unlock2D(); else buf->Unlock();

        if (rotation_ == 0) {
            out.data = dst; out.stride = static_cast<size_t>(w) * 4; out.width = w; out.height = h;
            out.hold = pixels;
            return true;
        }
        const int rw = (rotation_ & 1) ? h : w, rh = (rotation_ & 1) ? w : h;
        auto rot = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(rw) * rh * 4);
        const uint32_t* s = reinterpret_cast<const uint32_t*>(dst);
        uint32_t* t = reinterpret_cast<uint32_t*>(rot->data());
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                int rx, ry;
                if (rotation_ == 1) { rx = h - 1 - y; ry = x; }            // 90 degrees, clockwise
                else if (rotation_ == 2) { rx = w - 1 - x; ry = h - 1 - y; }
                else { rx = y; ry = w - 1 - x; }                            // 270
                t[static_cast<size_t>(ry) * rw + rx] = s[static_cast<size_t>(y) * w + x];
            }
        out.data = rot->data(); out.stride = static_cast<size_t>(rw) * 4; out.width = rw; out.height = rh;
        out.hold = rot;
        return true;
    }

    std::wstring path_;
    ComPtr<IMFSourceReader> videoRd_, audioRd_;
    int srcW_ = 0, srcH_ = 0;
    bool bottomUp_ = true;
    int rotation_ = 0;
    double videoTarget_ = 0.0, audioTarget_ = 0.0;
    bool audioTrim_ = false, videoEnded_ = false, audioEnded_ = false;
};

// ------------------------------------------------------------------ GIF (WIC)
class GifSource : public Source {
public:
    bool load(const std::string& path, std::string& error) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory_)))) {
            error = "WIC not available";
            return false;
        }
        const std::wstring wp = widen(path);
        if (FAILED(factory_->CreateDecoderFromFilename(wp.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder_))) {
            error = "cannot read GIF";
            return false;
        }
        UINT n = 0;
        decoder_->GetFrameCount(&n);
        if (n == 0) { error = "cannot read GIF"; return false; }

        UINT cw = 0, ch = 0;
        ComPtr<IWICMetadataQueryReader> dq;
        if (SUCCEEDED(decoder_->GetMetadataQueryReader(&dq))) {
            cw = readU16(dq.Get(), L"/logscrdesc/Width");
            ch = readU16(dq.Get(), L"/logscrdesc/Height");
        }
        if (cw == 0 || ch == 0) {
            ComPtr<IWICBitmapFrameDecode> f0;
            if (SUCCEEDED(decoder_->GetFrame(0, &f0))) f0->GetSize(&cw, &ch);
        }
        if (cw == 0 || ch == 0) { error = "invalid GIF size"; return false; }
        info.width = static_cast<int>(cw);
        info.height = static_cast<int>(ch);

        double t = 0.0;
        for (UINT i = 0; i < n; ++i) {
            ComPtr<IWICBitmapFrameDecode> fr;
            decoder_->GetFrame(i, &fr);
            ComPtr<IWICMetadataQueryReader> q;
            double d = 0.0;
            if (fr && SUCCEEDED(fr->GetMetadataQueryReader(&q))) d = readU16(q.Get(), L"/grctlext/Delay") / 100.0;
            if (d < 0.011) d = 0.1;   // as the browsers do
            start_.push_back(t);
            delay_.push_back(d);
            t += d;
        }
        info.duration = t;
        info.fps = static_cast<double>(n) / t;
        info.still_loops = n > 1;
        canvas_.assign(static_cast<size_t>(cw) * ch * 4, 0);
        return true;
    }

    bool seekVideo(double seconds) override {
        next_ = 0;
        while (next_ + 1 < start_.size() && start_[next_ + 1] <= seconds + 1e-6) ++next_;
        return true;
    }

    bool nextVideo(Frame& out) override {
        if (next_ >= start_.size()) return false;
        if (!composeTo(next_)) return false;
        auto pixels = std::make_shared<std::vector<uint8_t>>(canvas_);
        out.data = pixels->data(); out.stride = static_cast<size_t>(info.width) * 4;
        out.width = info.width; out.height = info.height;
        out.pts = start_[next_]; out.duration = delay_[next_];
        out.hold = pixels;
        ++next_;
        return true;
    }

    bool seekAudio(double) override { return false; }
    size_t readAudio(std::vector<float>&) override { return 0; }

private:
    static UINT readU16(IWICMetadataQueryReader* q, const wchar_t* name) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        UINT v = 0;
        if (SUCCEEDED(q->GetMetadataByName(name, &pv))) {
            if (pv.vt == VT_UI2) v = pv.uiVal;
            else if (pv.vt == VT_UI1) v = pv.bVal;
        }
        PropVariantClear(&pv);
        return v;
    }

    // Composes frame `idx` on the canvas, honoring the disposal of the previous ones
    bool composeTo(size_t idx) {
        if (idx == composed_ && haveComposed_) return true;
        if (!haveComposed_ || idx < composed_) {
            std::fill(canvas_.begin(), canvas_.end(), 0);
            haveComposed_ = false;
            prevDisposal_ = 0;
        }
        for (size_t i = haveComposed_ ? composed_ + 1 : 0; i <= idx; ++i) {
            if (!drawFrame(i)) return false;
            composed_ = i;
            haveComposed_ = true;
        }
        return true;
    }

    bool drawFrame(size_t i) {
        // disposal of the previous frame
        if (prevDisposal_ == 2) clearRect(prevRect_);
        else if (prevDisposal_ == 3 && !saved_.empty()) canvas_ = saved_;
        ComPtr<IWICBitmapFrameDecode> fr;
        if (FAILED(decoder_->GetFrame(static_cast<UINT>(i), &fr))) return false;
        ComPtr<IWICMetadataQueryReader> q;
        int left = 0, top = 0, disposal = 0;
        UINT fw = 0, fh = 0;
        fr->GetSize(&fw, &fh);
        if (SUCCEEDED(fr->GetMetadataQueryReader(&q))) {
            left = static_cast<int>(readU16(q.Get(), L"/imgdesc/Left"));
            top = static_cast<int>(readU16(q.Get(), L"/imgdesc/Top"));
            disposal = static_cast<int>(readU16(q.Get(), L"/grctlext/Disposal"));
        }
        if (disposal == 3) saved_ = canvas_; else saved_.clear();
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(factory_->CreateFormatConverter(&conv)) ||
            FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                    WICBitmapPaletteTypeCustom))) return false;
        std::vector<uint8_t> px(static_cast<size_t>(fw) * fh * 4);
        if (FAILED(conv->CopyPixels(nullptr, fw * 4, static_cast<UINT>(px.size()), px.data()))) return false;
        for (UINT y = 0; y < fh; ++y) {
            const int cy = top + static_cast<int>(y);
            if (cy < 0 || cy >= info.height) continue;
            for (UINT x = 0; x < fw; ++x) {
                const int cx = left + static_cast<int>(x);
                if (cx < 0 || cx >= info.width) continue;
                const uint8_t* s = &px[(static_cast<size_t>(y) * fw + x) * 4];
                if (s[3] == 0) continue;   // transparent: keeps what was there
                std::memcpy(&canvas_[(static_cast<size_t>(cy) * info.width + cx) * 4], s, 4);
            }
        }
        prevDisposal_ = disposal;
        prevRect_ = {left, top, left + static_cast<int>(fw), top + static_cast<int>(fh)};
        return true;
    }

    void clearRect(const RECT& r) {
        for (int y = std::max<int>(r.top, 0); y < std::min<int>(r.bottom, info.height); ++y)
            for (int x = std::max<int>(r.left, 0); x < std::min<int>(r.right, info.width); ++x)
                std::memset(&canvas_[(static_cast<size_t>(y) * info.width + x) * 4], 0, 4);
    }

    ComPtr<IWICImagingFactory> factory_;
    ComPtr<IWICBitmapDecoder> decoder_;
    std::vector<double> start_, delay_;
    size_t next_ = 0, composed_ = 0;
    bool haveComposed_ = false;
    int prevDisposal_ = 0;
    RECT prevRect_{0, 0, 0, 0};
    std::vector<uint8_t> canvas_, saved_;
};

}  // namespace

// ------------------------------------------------------------------ scaling (area / bilinear, separable)
namespace {

struct Tap { int start = 0; int count = 0; size_t weight = 0; };

// Area weights to shrink and linear ones to enlarge, from n inputs to m outputs
void makeTaps(int n, int m, std::vector<Tap>& taps, std::vector<float>& w) {
    taps.resize(static_cast<size_t>(m));
    const double ratio = static_cast<double>(n) / m;
    for (int o = 0; o < m; ++o) {
        Tap& t = taps[static_cast<size_t>(o)];
        t.weight = w.size();
        if (ratio > 1.0) {   // shrinking: average over the covered area
            const double a = o * ratio, b = (o + 1) * ratio;
            const int i0 = static_cast<int>(std::floor(a));
            const int i1 = std::min(n, static_cast<int>(std::ceil(b)));
            t.start = i0;
            t.count = std::max(1, i1 - i0);
            double sum = 0.0;
            const size_t base = w.size();
            for (int i = i0; i < i0 + t.count; ++i) {
                const double v = std::max(0.0, std::min<double>(i + 1, b) - std::max<double>(i, a));
                w.push_back(static_cast<float>(v));
                sum += v;
            }
            if (sum <= 0.0) { w[base] = 1.0f; sum = 1.0; }
            for (int k = 0; k < t.count; ++k) w[base + static_cast<size_t>(k)] = static_cast<float>(w[base + static_cast<size_t>(k)] / sum);
        } else {             // enlarging: bilinear at the pixel center
            const double c = (o + 0.5) * ratio - 0.5;
            int i0 = static_cast<int>(std::floor(c));
            const double f = c - i0;
            int i1 = i0 + 1;
            i0 = std::max(0, std::min(n - 1, i0));
            i1 = std::max(0, std::min(n - 1, i1));
            t.start = i0;
            t.count = i1 - i0 + 1;
            if (t.count == 1) w.push_back(1.0f);
            else { w.push_back(static_cast<float>(1.0 - f)); w.push_back(static_cast<float>(f)); }
        }
    }
}

}  // namespace

bool scale(const uint8_t* src, int sw, int sh, size_t srcStride,
           uint8_t* dst, int dw, int dh, size_t dstStride) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;
    if (sw == dw && sh == dh) {
        for (int y = 0; y < dh; ++y) std::memcpy(dst + y * dstStride, src + y * srcStride, static_cast<size_t>(dw) * 4);
        return true;
    }
    std::vector<Tap> tx, ty;
    std::vector<float> wx, wy;
    makeTaps(sw, dw, tx, wx);
    makeTaps(sh, dh, ty, wy);
    // 1st pass: horizontal, sh x dw (8 bits per channel)
    std::vector<uint8_t> mid(static_cast<size_t>(sh) * dw * 4);
    for (int y = 0; y < sh; ++y) {
        const uint8_t* row = src + static_cast<size_t>(y) * srcStride;
        uint8_t* o = &mid[static_cast<size_t>(y) * dw * 4];
        for (int x = 0; x < dw; ++x) {
            const Tap& t = tx[static_cast<size_t>(x)];
            float c0 = 0, c1 = 0, c2 = 0, c3 = 0;
            for (int k = 0; k < t.count; ++k) {
                const float wt = wx[t.weight + static_cast<size_t>(k)];
                const uint8_t* p = row + static_cast<size_t>(t.start + k) * 4;
                c0 += wt * p[0]; c1 += wt * p[1]; c2 += wt * p[2]; c3 += wt * p[3];
            }
            o[x * 4 + 0] = static_cast<uint8_t>(c0 + 0.5f);
            o[x * 4 + 1] = static_cast<uint8_t>(c1 + 0.5f);
            o[x * 4 + 2] = static_cast<uint8_t>(c2 + 0.5f);
            o[x * 4 + 3] = static_cast<uint8_t>(c3 + 0.5f);
        }
    }
    // 2o passo: vertical
    for (int y = 0; y < dh; ++y) {
        const Tap& t = ty[static_cast<size_t>(y)];
        uint8_t* o = dst + static_cast<size_t>(y) * dstStride;
        for (int x = 0; x < dw; ++x) {
            float c0 = 0, c1 = 0, c2 = 0, c3 = 0;
            for (int k = 0; k < t.count; ++k) {
                const float wt = wy[t.weight + static_cast<size_t>(k)];
                const uint8_t* p = &mid[(static_cast<size_t>(t.start + k) * dw + x) * 4];
                c0 += wt * p[0]; c1 += wt * p[1]; c2 += wt * p[2]; c3 += wt * p[3];
            }
            o[x * 4 + 0] = static_cast<uint8_t>(c0 + 0.5f);
            o[x * 4 + 1] = static_cast<uint8_t>(c1 + 0.5f);
            o[x * 4 + 2] = static_cast<uint8_t>(c2 + 0.5f);
            o[x * 4 + 3] = static_cast<uint8_t>(c3 + 0.5f);
        }
    }
    return true;
}

std::unique_ptr<Source> open(const std::string& path, std::string& error) {
    // COM of the thread that opens (and reads) the source: the Media class uses a single thread per source
    thread_local ThreadCom com;
    (void)com;
    const std::wstring wp = widen(path);
    if (GetFileAttributesW(wp.c_str()) == INVALID_FILE_ATTRIBUTES) { error = "file not found"; return nullptr; }
    unsigned char magic[12] = {0};
    if (FILE* f = nullptr; _wfopen_s(&f, wp.c_str(), L"rb") == 0 && f) {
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
    auto mf = std::make_unique<MfSource>();
    if (!mf->load(path, error)) return nullptr;
    return mf;
}

}  // namespace gr_movie
