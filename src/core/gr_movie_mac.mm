/**
 * @file gr_movie_mac.mm
 * @brief macOS implementation of gr_movie.h
 */
#import <AVFoundation/AVFoundation.h>
#import <Accelerate/Accelerate.h>
#import <ImageIO/ImageIO.h>
#include "gr_movie.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

namespace gr_movie {

bool scale(const uint8_t* src, int sw, int sh, size_t srcStride,
           uint8_t* dst, int dw, int dh, size_t dstStride) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;
    vImage_Buffer in = {const_cast<uint8_t*>(src), (vImagePixelCount)sh, (vImagePixelCount)sw, srcStride};
    vImage_Buffer out = {dst, (vImagePixelCount)dh, (vImagePixelCount)dw, dstStride};
    return vImageScale_ARGB8888(&in, &out, nullptr, kvImageEdgeExtend) == kvImageNoError;
}

namespace {

// ------------------------------------------------------------------ AVFoundation
class AVSource : public Source {
public:
    ~AVSource() override {
        [videoReader_ cancelReading];
        [audioReader_ cancelReading];
    }

    bool load(const std::string& path, std::string& error) {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
        asset_ = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey : @YES}];
        video_ = [[asset_ tracksWithMediaType:AVMediaTypeVideo] firstObject];
        audio_ = [[asset_ tracksWithMediaType:AVMediaTypeAudio] firstObject];
        if (!video_ && !audio_) { error = "no readable video or audio track"; return false; }
        info.duration = CMTimeGetSeconds(asset_.duration);
        if (!(info.duration > 0.0)) { error = "unknown duration"; return false; }

        if (video_) {
            const CGAffineTransform t = video_.preferredTransform;
            const int quarter = static_cast<int>(std::lround(std::atan2(t.b, t.a) / (M_PI / 2.0)));
            rotation_ = ((quarter % 4) + 4) % 4;   // clockwise quarter turns
            const CGSize s = video_.naturalSize;
            info.width = static_cast<int>(std::lround(std::fabs(s.width)));
            info.height = static_cast<int>(std::lround(std::fabs(s.height)));
            if (rotation_ & 1) std::swap(info.width, info.height);
            info.fps = video_.nominalFrameRate;
            Frame probe;
            if (!seekVideo(0.0) || !nextVideo(probe)) { error = "video codec not supported"; return false; }
        }
        if (audio_) {
            NSArray* formats = audio_.formatDescriptions;
            const AudioStreamBasicDescription* d = nullptr;
            if (formats.count > 0)
                d = CMAudioFormatDescriptionGetStreamBasicDescription((__bridge CMAudioFormatDescriptionRef)formats[0]);
            if (!d || d->mChannelsPerFrame == 0 || d->mSampleRate <= 0) { error = "unknown audio format"; return false; }
            info.channels = static_cast<int>(d->mChannelsPerFrame);
            info.sampleRate = d->mSampleRate;
            std::vector<float> probe;
            if (!seekAudio(0.0) || readAudio(probe) == 0) { error = "audio codec not supported"; return false; }
        }
        return (!video_ || seekVideo(0.0)) && (!audio_ || seekAudio(0.0));
    }

    bool seekVideo(double seconds) override {
        @autoreleasepool {
        [videoReader_ cancelReading];
        videoReader_ = nil;
        videoOut_ = nil;
        if (!video_) return false;
        NSDictionary* settings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)};
        videoOut_ = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:video_ outputSettings:settings];
        videoOut_.alwaysCopiesSampleData = NO;
        videoReader_ = makeReader(videoOut_, CMTimeMakeWithSeconds(seconds, 600000));
        return videoReader_ != nil;
        }
    }

    bool nextVideo(Frame& out) override {
        @autoreleasepool {
        if (!videoReader_) return false;
        for (;;) {
            CMSampleBufferRef sb = [videoOut_ copyNextSampleBuffer];
            if (!sb) return false;
            CVImageBufferRef img = CMSampleBufferGetImageBuffer(sb);
            if (!img) { CFRelease(sb); continue; }      // markers without an image
            out.pts = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb));
            double dur = CMTimeGetSeconds(CMSampleBufferGetDuration(sb));
            if (!(dur > 0.0)) dur = info.fps > 0 ? 1.0 / info.fps : 1.0 / 30.0;
            out.duration = dur;
            CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
            const int w = static_cast<int>(CVPixelBufferGetWidth(img));
            const int h = static_cast<int>(CVPixelBufferGetHeight(img));
            const size_t stride = CVPixelBufferGetBytesPerRow(img);
            uint8_t* base = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(img));
            if (rotation_ == 0) {
                out.data = base; out.stride = stride; out.width = w; out.height = h;
                out.hold = std::shared_ptr<void>(sb, [img](void* p) {
                    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
                    CFRelease((CMSampleBufferRef)p);
                });
            } else {
                const int rw = (rotation_ & 1) ? h : w, rh = (rotation_ & 1) ? w : h;
                auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(rw) * rh * 4);
                vImage_Buffer in = {base, (vImagePixelCount)h, (vImagePixelCount)w, stride};
                vImage_Buffer rot = {pixels->data(), (vImagePixelCount)rh, (vImagePixelCount)rw, (size_t)rw * 4};
                const uint8_t rotationConstant = rotation_ == 1 ? kRotate90DegreesClockwise
                                                 : rotation_ == 2 ? kRotate180DegreesClockwise
                                                                  : kRotate270DegreesClockwise;
                const Pixel_8888 black = {0, 0, 0, 255};
                vImageRotate90_ARGB8888(&in, &rot, rotationConstant, black, kvImageNoFlags);
                CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
                CFRelease(sb);
                out.data = pixels->data(); out.stride = (size_t)rw * 4; out.width = rw; out.height = rh;
                out.hold = pixels;
            }
            return true;
        }
        }
    }

    bool seekAudio(double seconds) override {
        @autoreleasepool {
        [audioReader_ cancelReading];
        audioReader_ = nil;
        audioOut_ = nil;
        if (!audio_) return false;
        NSDictionary* settings = @{
            AVFormatIDKey : @(kAudioFormatLinearPCM),
            AVLinearPCMBitDepthKey : @32,
            AVLinearPCMIsFloatKey : @YES,
            AVLinearPCMIsBigEndianKey : @NO,
            AVLinearPCMIsNonInterleaved : @NO
        };
        audioOut_ = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:audio_ outputSettings:settings];
        audioOut_.alwaysCopiesSampleData = NO;
        audioReader_ = makeReader(audioOut_, CMTimeMakeWithSeconds(seconds, static_cast<int32_t>(std::lround(info.sampleRate))));
        return audioReader_ != nil;
        }
    }

    size_t readAudio(std::vector<float>& out) override {
        @autoreleasepool {
        if (!audioReader_ || info.channels <= 0) return 0;
        for (;;) {
            CMSampleBufferRef sb = [audioOut_ copyNextSampleBuffer];
            if (!sb) return 0;
            CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sb);
            const size_t bytes = block ? CMBlockBufferGetDataLength(block) : 0;
            const size_t frames = bytes / (sizeof(float) * static_cast<size_t>(info.channels));
            if (frames == 0) { CFRelease(sb); continue; }
            const size_t at = out.size();
            out.resize(at + frames * static_cast<size_t>(info.channels));
            const OSStatus err = CMBlockBufferCopyDataBytes(block, 0, frames * sizeof(float) * info.channels, out.data() + at);
            CFRelease(sb);
            if (err != noErr) { out.resize(at); return 0; }
            return frames;
        }
        }
    }

private:
    AVAssetReader* makeReader(AVAssetReaderOutput* output, CMTime start) {
        NSError* err = nil;
        AVAssetReader* r = [AVAssetReader assetReaderWithAsset:asset_ error:&err];
        if (!r || ![r canAddOutput:output]) return nil;
        [r addOutput:output];
        if (CMTimeCompare(start, kCMTimeZero) > 0) r.timeRange = CMTimeRangeMake(start, kCMTimePositiveInfinity);
        return [r startReading] ? r : nil;
    }

    AVURLAsset* asset_ = nil;
    AVAssetTrack* video_ = nil;
    AVAssetTrack* audio_ = nil;
    AVAssetReader* videoReader_ = nil;
    AVAssetReader* audioReader_ = nil;
    AVAssetReaderTrackOutput* videoOut_ = nil;
    AVAssetReaderTrackOutput* audioOut_ = nil;
    int rotation_ = 0;
};

// ------------------------------------------------------------------ GIF (ImageIO)
class GifSource : public Source {
public:
    ~GifSource() override { if (src_) CFRelease(src_); }

    bool load(const std::string& path, std::string& error) {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
        src_ = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
        const size_t n = src_ ? CGImageSourceGetCount(src_) : 0;
        if (n == 0) { error = "cannot read GIF"; return false; }
        double t = 0.0;
        for (size_t i = 0; i < n; ++i) {
            NSDictionary* props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src_, i, nullptr));
            NSDictionary* gif = props[(id)kCGImagePropertyGIFDictionary];
            double d = [gif[(id)kCGImagePropertyGIFUnclampedDelayTime] doubleValue];
            if (d <= 0.0) d = [gif[(id)kCGImagePropertyGIFDelayTime] doubleValue];
            if (d < 0.011) d = 0.1;       // as the browsers do
            start_.push_back(t);
            delay_.push_back(d);
            t += d;
            if (i == 0) {
                info.width = [props[(id)kCGImagePropertyPixelWidth] intValue];
                info.height = [props[(id)kCGImagePropertyPixelHeight] intValue];
            }
        }
        if (info.width <= 0 || info.height <= 0) { error = "invalid GIF size"; return false; }
        info.duration = t;
        info.fps = static_cast<double>(n) / t;
        info.still_loops = n > 1;
        return true;
    }

    bool seekVideo(double seconds) override {
        @autoreleasepool {
        next_ = 0;
        while (next_ + 1 < start_.size() && start_[next_ + 1] <= seconds + 1e-6) ++next_;
        return true;
        }
    }

    bool nextVideo(Frame& out) override {
        @autoreleasepool {
        if (next_ >= start_.size()) return false;
        CGImageRef img = CGImageSourceCreateImageAtIndex(src_, next_, nullptr);
        if (!img) return false;
        auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(info.width) * info.height * 4, 0);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        // BGRA with premultiplied alpha: transparency composes over black
        CGContextRef ctx = CGBitmapContextCreate(pixels->data(), info.width, info.height, 8, info.width * 4, cs,
                                                 (uint32_t)kCGImageAlphaPremultipliedFirst | (uint32_t)kCGBitmapByteOrder32Little);
        CGColorSpaceRelease(cs);
        if (!ctx) { CGImageRelease(img); return false; }
        CGContextDrawImage(ctx, CGRectMake(0, 0, info.width, info.height), img);
        CGContextRelease(ctx);
        CGImageRelease(img);
        out.data = pixels->data(); out.stride = (size_t)info.width * 4;
        out.width = info.width; out.height = info.height;
        out.pts = start_[next_]; out.duration = delay_[next_];
        out.hold = pixels;
        ++next_;
        return true;
        }
    }

    bool seekAudio(double) override { return false; }
    size_t readAudio(std::vector<float>&) override { return 0; }

private:
    CGImageSourceRef src_ = nullptr;
    std::vector<double> start_, delay_;
    size_t next_ = 0;
};

}  // namespace

std::unique_ptr<Source> open(const std::string& path, std::string& error) {
    @autoreleasepool {
        if (access(path.c_str(), R_OK) != 0) { error = "file not found"; return nullptr; }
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
        auto av = std::make_unique<AVSource>();
        if (!av->load(path, error)) return nullptr;
        return av;
    }
}

}  // namespace gr_movie
