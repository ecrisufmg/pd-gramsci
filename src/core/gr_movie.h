/**
 * @file gr_movie.h
 * @brief Decoding of movies and GIFs (macOS: AVFoundation, ImageIO, Accelerate)
 *
 * Plain C++ interface; the implementation is in gr_movie_mac.mm. Each Source is used by a single
 * thread. Only the formats read by the system itself (mp4, mov, m4v) and gif.
 */
#ifndef GR_MOVIE_H
#define GR_MOVIE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gr_movie {

struct Info {
    int width = 0, height = 0;   // with the rotation of the file already applied
    double duration = 0.0;       // seconds
    double fps = 0.0;
    int channels = 0;            // 0 = no audio
    double sampleRate = 0.0;
    bool still_loops = false;    // animated GIF: loops by default
};

// BGRA frame; `hold` keeps the pixels alive
struct Frame {
    const uint8_t* data = nullptr;
    size_t stride = 0;
    int width = 0, height = 0;
    double pts = 0.0, duration = 0.0;
    std::shared_ptr<void> hold;
};

class Source {
public:
    virtual ~Source() = default;
    Info info;
    // Positions the reading; the next nextVideo() returns the frame visible at `seconds`
    virtual bool seekVideo(double seconds) = 0;
    virtual bool nextVideo(Frame& out) = 0;                    // false no fim
    virtual bool seekAudio(double seconds) = 0;
    // Appends interleaved samples (info.channels per frame); returns the frames read, 0 at the end
    virtual size_t readAudio(std::vector<float>& out) = 0;
};

std::unique_ptr<Source> open(const std::string& path, std::string& error);

// Resizes a BGRA frame into dst (dw x dh pixels, dstStride bytes per line)
bool scale(const uint8_t* src, int sw, int sh, size_t srcStride,
           uint8_t* dst, int dw, int dh, size_t dstStride);

}  // namespace gr_movie

#endif
