/**
 * @file gr_wavwrite.h
 * @brief Writing audio files without soundfiler: WAV 16/24 bit integer and 32 bit float.
 *
 *   - WavFile        streaming RIFF writer (header patched when closed); WAVE_FORMAT_EXTENSIBLE above 2 channels
 *   - uniquePath()   folder + name + ".wav", with "-1", "-2"... added when the file exists (unless overwriting)
 *   - DiskStream     recording straight to disk: the audio thread pushes interleaved blocks into a lock free
 *                    ring (one producer, one consumer) and a writer thread drains it to the file. Blocks that
 *                    do not fit are replaced by silence, so the file keeps its timing, and the WAV header is
 *                    brought up to date every couple of seconds, so the file opens even if Pd dies
 *   - WriteJobs      one-shot writes (a buffer or a range of it) on their own threads, polled from the Pd thread
 *
 * Nothing here allocates, locks or touches the disk in the audio thread: only DiskStream::push().
 */
#ifndef GR_WAVWRITE_H
#define GR_WAVWRITE_H

#include "m_pd.h"
#include "gr_adm.h"
#include "../third_party/vorbis/include/vorbis/vorbisenc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace gramsci {
namespace wavwrite {

enum class Format { Pcm16, Pcm24, Float32 };
enum class Container { Wav, Aiff, Flac, Ogg };

inline Container detectContainer(const std::string& path) {
    std::string ext = std::filesystem::path(path).extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".aif" || ext == ".aiff" || ext == ".aifc") return Container::Aiff;
    if (ext == ".flac") return Container::Flac;
    if (ext == ".ogg" || ext == ".oga") return Container::Ogg;
    return Container::Wav;
}

inline Format parseFormat(const std::string& s, Format dflt = Format::Pcm24) {
    if (s == "16") return Format::Pcm16;
    if (s == "24") return Format::Pcm24;
    if (s == "32" || s == "32f" || s == "float") return Format::Float32;
    return dflt;
}
inline const char* formatName(Format f) { return f == Format::Pcm16 ? "16" : f == Format::Pcm24 ? "24" : "32f"; }
inline int formatBytes(Format f) { return f == Format::Pcm16 ? 2 : f == Format::Pcm24 ? 3 : 4; }

class WavFile {
public:
    ~WavFile() { close(); }

    bool open(const std::string& path, int channels, double rate, Format fmt, const adm::AdmScene* adm = nullptr) {
        close();
        if (channels < 1 || channels > 1024) return false;
        f_ = std::fopen(path.c_str(), "wb");
        if (!f_) return false;
        ch_ = channels;
        fmt_ = fmt;
        rate_ = static_cast<uint32_t>(std::lround(rate));
        frames_ = 0;
        ext_ = channels > 2;
        if (adm && !adm->empty()) adm_ = *adm;
        else adm_.clear();
        writeHeader();
        return true;
    }

    bool isOpen() const { return f_ != nullptr; }
    uint64_t frames() const { return frames_; }

    // `frames` interleaved frames
    bool write(const float* interleaved, size_t frames) {
        if (!f_) return false;
        const size_t count = frames * static_cast<size_t>(ch_);
        const int w = formatBytes(fmt_);
        scratch_.resize(count * static_cast<size_t>(w));
        uint8_t* o = scratch_.data();
        for (size_t i = 0; i < count; ++i) {
            const float x = std::isfinite(interleaved[i]) ? interleaved[i] : 0.0f;
            if (fmt_ == Format::Float32) {
                std::memcpy(o, &x, 4);
            } else {
                const double scale = fmt_ == Format::Pcm16 ? 32767.0 : 8388607.0;
                const double lo = fmt_ == Format::Pcm16 ? -32768.0 : -8388608.0;
                const int32_t v = static_cast<int32_t>(std::lround(std::clamp(static_cast<double>(x) * scale, lo, scale)));
                o[0] = static_cast<uint8_t>(v & 0xff);
                o[1] = static_cast<uint8_t>((v >> 8) & 0xff);
                if (w == 3) o[2] = static_cast<uint8_t>((v >> 16) & 0xff);
            }
            o += w;
        }
        if (std::fwrite(scratch_.data(), 1, scratch_.size(), f_) != scratch_.size()) return false;
        frames_ += frames;
        return true;
    }

    // Writes the current sizes into the header and goes back to the end: the file on disk is complete up
    // to here
    bool checkpoint() {
        if (!f_) return false;
        const uint64_t dataBytes = frames_ * static_cast<uint64_t>(ch_) * static_cast<uint64_t>(formatBytes(fmt_));
        if (std::fflush(f_) != 0 || std::fseek(f_, 0, SEEK_SET) != 0) return false;
        writeHeader(dataBytes);
        const bool back = std::fseek(f_, 0, SEEK_END) == 0;
        return std::fflush(f_) == 0 && back;
    }

    bool close() {
        if (!f_) return true;
        bool ok = true;
        const uint64_t dataBytes = frames_ * static_cast<uint64_t>(ch_) * static_cast<uint64_t>(formatBytes(fmt_));
        if (dataBytes & 1) { const uint8_t pad = 0; std::fwrite(&pad, 1, 1, f_); }
        uint64_t extraBytes = 0;
        if (!adm_.empty()) {
            std::vector<uint8_t> chna, axml;
            adm::buildAdmChunks(adm_, ch_, chna, axml);
            auto writeChunk = [&](const char id[4], const std::vector<uint8_t>& body) {
                uint8_t chdr[8];
                std::memcpy(chdr, id, 4);
                put32(chdr + 4, static_cast<uint32_t>(body.size()));
                std::fwrite(chdr, 1, 8, f_);
                std::fwrite(body.data(), 1, body.size(), f_);
                if (body.size() & 1) { const uint8_t pad = 0; std::fwrite(&pad, 1, 1, f_); }
                extraBytes += 8 + body.size() + (body.size() & 1);
            };
            writeChunk("chna", chna);
            writeChunk("axml", axml);
        }
        std::fseek(f_, 0, SEEK_SET);
        writeHeader(dataBytes, extraBytes);
        ok = std::fclose(f_) == 0;
        f_ = nullptr;
        adm_.clear();
        return ok;
    }

private:
    static void put16(uint8_t* p, uint32_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
    static void put32(uint8_t* p, uint32_t v) { put16(p, v & 0xffff); put16(p + 2, v >> 16); }
    static void put64(uint8_t* p, uint64_t v) { put32(p, static_cast<uint32_t>(v)); put32(p + 4, static_cast<uint32_t>(v >> 32)); }

    void writeHeader(uint64_t dataBytes = 0, uint64_t extraBytes = 0) {
        // Reserve 36 bytes for JUNK (upgraded to ds64 if RF64 is needed for >4 GB)
        uint8_t h[104] = {};
        const uint32_t fmtLen = ext_ ? 40 : 16;
        const size_t head = 12 + 36 + 8 + fmtLen + 8;
        const uint64_t totalRiff = (head - 8) + dataBytes + (dataBytes & 1) + extraBytes;
        const bool rf64 = (totalRiff > 0xFFFFFF00ULL) || (dataBytes > 0xFFFFFF00ULL);

        std::memcpy(h, rf64 ? "RF64" : "RIFF", 4);
        put32(h + 4, rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(totalRiff));
        std::memcpy(h + 8, "WAVE", 4);

        if (rf64) {
            std::memcpy(h + 12, "ds64", 4);
            put32(h + 16, 28);
            put64(h + 20, totalRiff);
            put64(h + 28, dataBytes);
            put64(h + 36, frames_);
            put32(h + 44, 0);
        } else {
            std::memcpy(h + 12, "JUNK", 4);
            put32(h + 16, 28);
        }

        size_t o = 48;
        std::memcpy(h + o, "fmt ", 4);
        put32(h + o + 4, fmtLen);
        const bool flt = fmt_ == Format::Float32;
        put16(h + o + 8, ext_ ? 0xFFFE : (flt ? 3 : 1));
        put16(h + o + 10, static_cast<uint32_t>(ch_));
        put32(h + o + 12, rate_);
        const uint32_t bytes = static_cast<uint32_t>(formatBytes(fmt_));
        put32(h + o + 16, rate_ * bytes * static_cast<uint32_t>(ch_));
        put16(h + o + 20, bytes * static_cast<uint32_t>(ch_));
        put16(h + o + 22, bytes * 8);
        o += 24;
        if (ext_) {
            put16(h + o, 22);
            put16(h + o + 2, bytes * 8);
            put32(h + o + 4, 0);                               // channel mask: unspecified
            put16(h + o + 8, flt ? 3 : 1);                     // sub format GUID: 0000000x-0000-0010-8000-00aa00389b71
            static const uint8_t guid[14] = {0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71};
            std::memcpy(h + o + 10, guid, 14);
            o += 24;
        }
        std::memcpy(h + o, "data", 4);
        put32(h + o + 4, rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(dataBytes));
        std::fwrite(h, 1, o + 8, f_);
    }

    FILE* f_ = nullptr;
    int ch_ = 0;
    Format fmt_ = Format::Pcm24;
    uint32_t rate_ = 48000;
    uint64_t frames_ = 0;
    bool ext_ = false;
    adm::AdmScene adm_;
    std::vector<uint8_t> scratch_;
};

// ---------------------------------------------------------------------------------------- AIFF / AIFC
class AiffFile {
public:
    ~AiffFile() { close(); }

    bool open(const std::string& path, int channels, double rate, Format fmt) {
        close();
        if (channels < 1 || channels > 1024 || !(rate > 0.0)) return false;
        f_ = std::fopen(path.c_str(), "wb");
        if (!f_) return false;
        ch_ = channels;
        fmt_ = fmt;
        rate_ = rate;
        frames_ = 0;
        writeHeader();
        return true;
    }

    bool isOpen() const { return f_ != nullptr; }
    uint64_t frames() const { return frames_; }

    bool write(const float* interleaved, size_t frames) {
        if (!f_) return false;
        const size_t count = frames * static_cast<size_t>(ch_);
        const int w = formatBytes(fmt_);
        scratch_.resize(count * static_cast<size_t>(w));
        uint8_t* o = scratch_.data();
        for (size_t i = 0; i < count; ++i) {
            const float x = std::isfinite(interleaved[i]) ? interleaved[i] : 0.0f;
            if (fmt_ == Format::Float32) {
                uint32_t u = 0;
                std::memcpy(&u, &x, 4);
                put32BE(o, u);
            } else {
                const double scale = fmt_ == Format::Pcm16 ? 32767.0 : 8388607.0;
                const double lo = fmt_ == Format::Pcm16 ? -32768.0 : -8388608.0;
                const int32_t v = static_cast<int32_t>(std::lround(std::clamp(static_cast<double>(x) * scale, lo, scale)));
                if (w == 2) {
                    o[0] = static_cast<uint8_t>((v >> 8) & 0xff);
                    o[1] = static_cast<uint8_t>(v & 0xff);
                } else {
                    o[0] = static_cast<uint8_t>((v >> 16) & 0xff);
                    o[1] = static_cast<uint8_t>((v >> 8) & 0xff);
                    o[2] = static_cast<uint8_t>(v & 0xff);
                }
            }
            o += w;
        }
        if (std::fwrite(scratch_.data(), 1, scratch_.size(), f_) != scratch_.size()) return false;
        frames_ += frames;
        return true;
    }

    bool close() {
        if (!f_) return true;
        const uint64_t pcmBytes = frames_ * static_cast<uint64_t>(ch_) * static_cast<uint64_t>(formatBytes(fmt_));
        if (pcmBytes & 1) { const uint8_t pad = 0; std::fwrite(&pad, 1, 1, f_); }
        std::fseek(f_, 0, SEEK_SET);
        writeHeader(pcmBytes);
        const bool ok = std::fclose(f_) == 0;
        f_ = nullptr;
        return ok;
    }

private:
    static void put16BE(uint8_t* p, uint32_t v) { p[0] = (v >> 8) & 0xff; p[1] = v & 0xff; }
    static void put32BE(uint8_t* p, uint32_t v) { put16BE(p, v >> 16); put16BE(p + 2, v & 0xffff); }
    static void putExtended80BE(uint8_t* p, double val) {
        std::memset(p, 0, 10);
        if (!(val > 0.0) || !std::isfinite(val)) return;
        int exp = 0;
        double m = std::frexp(val, &exp);
        const int e = exp - 1 + 16383;
        p[0] = static_cast<uint8_t>((e >> 8) & 0x7f);
        p[1] = static_cast<uint8_t>(e & 0xff);
        m *= 2.0;  // [1, 2)
        const uint32_t hi = static_cast<uint32_t>(m * 2147483648.0);  // 2^31
        const double rem = m * 2147483648.0 - static_cast<double>(hi);
        const uint32_t lo = static_cast<uint32_t>(rem * 4294967296.0);
        put32BE(p + 2, hi);
        put32BE(p + 6, lo);
    }

    void writeHeader(uint64_t pcmBytes = 0) {
        const bool aifc = (fmt_ == Format::Float32);
        uint8_t h[128] = {};
        size_t o = 0;
        std::memcpy(h + o, "FORM", 4); o += 4;
        const size_t sizePos = o; o += 4;
        std::memcpy(h + o, aifc ? "AIFC" : "AIFF", 4); o += 4;
        if (aifc) {
            std::memcpy(h + o, "FVER", 4); o += 4;
            put32BE(h + o, 4); o += 4;
            put32BE(h + o, 0xA2805140u); o += 4;
        }
        std::memcpy(h + o, "COMM", 4); o += 4;
        const uint32_t commSize = aifc ? 44 : 18;
        put32BE(h + o, commSize); o += 4;
        put16BE(h + o, static_cast<uint32_t>(ch_)); o += 2;
        put32BE(h + o, static_cast<uint32_t>(std::min<uint64_t>(frames_, 0xFFFFFFFFu))); o += 4;
        put16BE(h + o, static_cast<uint32_t>(formatBytes(fmt_) * 8)); o += 2;
        putExtended80BE(h + o, rate_); o += 10;
        if (aifc) {
            std::memcpy(h + o, "fl32", 4); o += 4;
            static const char pstr[23] = "\x14" "32-bit floating point";  // 1 + 20 + 1 pad = 22 bytes (+ NUL)
            std::memcpy(h + o, pstr, 22); o += 22;
        }
        std::memcpy(h + o, "SSND", 4); o += 4;
        const uint32_t ssndSize = static_cast<uint32_t>(std::min<uint64_t>(pcmBytes + 8, 0xFFFFFFFFu - 128));
        put32BE(h + o, ssndSize); o += 4;
        put32BE(h + o, 0); o += 4;  // offset
        put32BE(h + o, 0); o += 4;  // blockSize
        const uint32_t formSize = static_cast<uint32_t>((o - 8) + pcmBytes + (pcmBytes & 1));
        put32BE(h + sizePos, formSize);
        std::fwrite(h, 1, o, f_);
    }

    FILE* f_ = nullptr;
    int ch_ = 0;
    Format fmt_ = Format::Pcm24;
    double rate_ = 48000.0;
    uint64_t frames_ = 0;
    std::vector<uint8_t> scratch_;
};

// ---------------------------------------------------------------------------------------- FLAC (lossless Fixed-LPC + Rice)
class FlacFile {
public:
    ~FlacFile() { close(); }

    bool open(const std::string& path, int channels, double rate, Format fmt) {
        close();
        if (channels < 1 || channels > 8 || !(rate > 0.0)) return false;
        f_ = std::fopen(path.c_str(), "wb");
        if (!f_) return false;
        ch_ = channels;
        bps_ = (fmt == Format::Pcm16) ? 16 : 24;
        rate_ = static_cast<uint32_t>(std::lround(rate));
        frames_ = 0;
        frame_idx_ = 0;
        buf_.assign(static_cast<size_t>(ch_), {});
        for (auto& c : buf_) c.reserve(kBlockSize);
        writeStreamHeader();
        return true;
    }

    bool isOpen() const { return f_ != nullptr; }
    uint64_t frames() const { return frames_; }

    bool write(const float* interleaved, size_t frames) {
        if (!f_) return false;
        const double scale = (bps_ == 16) ? 32767.0 : 8388607.0;
        const double lo = (bps_ == 16) ? -32768.0 : -8388608.0;
        for (size_t i = 0; i < frames; ++i) {
            for (int c = 0; c < ch_; ++c) {
                const float x = interleaved[i * static_cast<size_t>(ch_) + static_cast<size_t>(c)];
                const double s = std::isfinite(x) ? static_cast<double>(x) * scale : 0.0;
                buf_[static_cast<size_t>(c)].push_back(static_cast<int32_t>(std::lround(std::clamp(s, lo, scale))));
            }
            ++frames_;
            if (buf_[0].size() >= kBlockSize) {
                if (!flushBlock()) return false;
            }
        }
        return true;
    }

    bool close() {
        if (!f_) return true;
        bool ok = true;
        if (!buf_.empty() && !buf_[0].empty()) ok = flushBlock();
        std::fseek(f_, 0, SEEK_SET);
        writeStreamHeader();
        ok = (std::fclose(f_) == 0) && ok;
        f_ = nullptr;
        return ok;
    }

private:
    static constexpr size_t kBlockSize = 4096;

    struct BitWriter {
        std::vector<uint8_t> bytes;
        uint64_t acc = 0;
        int bits = 0;

        void putBits(uint32_t v, int n) {
            for (int i = n - 1; i >= 0; --i) {
                acc = (acc << 1) | ((v >> i) & 1u);
                if (++bits == 8) {
                    bytes.push_back(static_cast<uint8_t>(acc & 0xff));
                    acc = 0;
                    bits = 0;
                }
            }
        }
        void putSigned(int32_t v, int n) {
            putBits(static_cast<uint32_t>(v) & ((n == 32) ? 0xFFFFFFFFu : ((1u << n) - 1u)), n);
        }
        void putUnaryZeros(uint32_t q) {
            for (uint32_t i = 0; i < q; ++i) putBits(0, 1);
            putBits(1, 1);
        }
        void alignByte() {
            if (bits > 0) putBits(0, 8 - bits);
        }
    };

    static uint8_t crc8(const uint8_t* data, size_t len) {
        uint8_t c = 0;
        for (size_t i = 0; i < len; ++i) {
            c ^= data[i];
            for (int b = 0; b < 8; ++b) c = (c & 0x80) ? static_cast<uint8_t>((c << 1) ^ 0x07) : static_cast<uint8_t>(c << 1);
        }
        return c;
    }

    static uint16_t crc16(const uint8_t* data, size_t len) {
        uint16_t c = 0;
        for (size_t i = 0; i < len; ++i) {
            c ^= static_cast<uint16_t>(data[i]) << 8;
            for (int b = 0; b < 8; ++b) c = (c & 0x8000) ? static_cast<uint16_t>((c << 1) ^ 0x8005) : static_cast<uint16_t>(c << 1);
        }
        return c;
    }

    static void putUtf8(BitWriter& bw, uint64_t v) {
        if (v < 0x80) {
            bw.putBits(static_cast<uint32_t>(v), 8);
            return;
        }
        int len = 2;
        uint64_t lim = 0x800;
        while (v >= lim && len < 7) { ++len; lim <<= 5; }
        const uint8_t lead = static_cast<uint8_t>((0xFF << (8 - len)) | (v >> (6 * (len - 1))));
        bw.putBits(lead, 8);
        for (int i = len - 2; i >= 0; --i) {
            bw.putBits(static_cast<uint32_t>(0x80 | ((v >> (6 * i)) & 0x3F)), 8);
        }
    }

    void writeStreamHeader() {
        uint8_t h[42] = {};
        std::memcpy(h, "fLaC", 4);
        h[4] = 0x80;  // last metadata block, type 0 (STREAMINFO)
        h[5] = 0; h[6] = 0; h[7] = 34;
        // min/max blocksize = 4096
        h[8] = (kBlockSize >> 8) & 0xff; h[9] = kBlockSize & 0xff;
        h[10] = h[8]; h[11] = h[9];
        // min/max framesize = 0 (bytes 12..17)
        // 20-bit sampleRate | 3-bit (ch-1) | 5-bit (bps-1) | 36-bit totalSamples
        const uint64_t sr = std::min<uint64_t>(rate_, 0xFFFFFu);
        const uint64_t ch1 = static_cast<uint64_t>(ch_ - 1);
        const uint64_t bps1 = static_cast<uint64_t>(bps_ - 1);
        const uint64_t tot = frames_ & 0xFFFFFFFFFULL;
        const uint64_t pack = (sr << 44) | (ch1 << 41) | (bps1 << 36) | tot;
        for (int i = 0; i < 8; ++i) h[18 + i] = static_cast<uint8_t>((pack >> (56 - 8 * i)) & 0xff);
        std::fwrite(h, 1, sizeof(h), f_);
    }

    static void encodeSubframe(BitWriter& bw, const std::vector<int32_t>& s, int bps) {
        const size_t n = s.size();
        int bestOrd = 0;
        uint64_t bestSum = UINT64_MAX;
        std::vector<int64_t> res(n, 0), bestRes(n, 0);

        const int maxOrd = static_cast<int>(std::min<size_t>(4, n));
        for (int ord = 0; ord <= maxOrd; ++ord) {
            uint64_t sum = 0;
            for (size_t i = static_cast<size_t>(ord); i < n; ++i) {
                int64_t r = s[i];
                if (ord == 1) r -= s[i - 1];
                else if (ord == 2) r -= 2LL * s[i - 1] - s[i - 2];
                else if (ord == 3) r -= 3LL * s[i - 1] - 3LL * s[i - 2] + s[i - 3];
                else if (ord == 4) r -= 4LL * s[i - 1] - 6LL * s[i - 2] + 4LL * s[i - 3] - s[i - 4];
                res[i] = r;
                sum += static_cast<uint64_t>(r < 0 ? -r : r);
            }
            if (sum < bestSum) {
                bestSum = sum;
                bestOrd = ord;
                bestRes = res;
            }
        }

        const size_t rem = n - static_cast<size_t>(bestOrd);
        const double mean = rem > 0 ? static_cast<double>(bestSum) / static_cast<double>(rem) : 0.0;
        int k = (mean >= 1.0) ? static_cast<int>(std::floor(std::log2(mean))) : 0;
        k = std::clamp(k, 0, 14);

        uint64_t maxQ = 0;
        uint64_t riceBits = static_cast<uint64_t>(bestOrd) * static_cast<uint64_t>(bps) + 6 + rem * static_cast<uint64_t>(k + 1);
        for (size_t i = static_cast<size_t>(bestOrd); i < n; ++i) {
            const int64_t r = bestRes[i];
            const uint64_t u = (r >= 0) ? static_cast<uint64_t>(r) * 2ULL : (static_cast<uint64_t>(-r) * 2ULL - 1ULL);
            const uint64_t q = u >> k;
            if (q > maxQ) maxQ = q;
            riceBits += q;
        }

        const uint64_t verbatimBits = n * static_cast<uint64_t>(bps);
        if (maxQ > 1024 || riceBits >= verbatimBits) {
            bw.putBits(0x02, 8);  // VERBATIM subframe
            for (size_t i = 0; i < n; ++i) bw.putSigned(s[i], bps);
            return;
        }

        bw.putBits(static_cast<uint32_t>((0x08 | bestOrd) << 1), 8);  // FIXED subframe, no wasted bits
        for (int i = 0; i < bestOrd; ++i) bw.putSigned(s[static_cast<size_t>(i)], bps);
        bw.putBits(0, 2);  // residual coding method 00 (4-bit Rice param)
        bw.putBits(0, 4);  // partition order 0 (1 partition)
        bw.putBits(static_cast<uint32_t>(k), 4);
        const uint32_t kmask = (k > 0) ? ((1u << k) - 1u) : 0u;
        for (size_t i = static_cast<size_t>(bestOrd); i < n; ++i) {
            const int64_t r = bestRes[i];
            const uint64_t u = (r >= 0) ? static_cast<uint64_t>(r) * 2ULL : (static_cast<uint64_t>(-r) * 2ULL - 1ULL);
            bw.putUnaryZeros(static_cast<uint32_t>(u >> k));
            if (k > 0) bw.putBits(static_cast<uint32_t>(u & kmask), k);
        }
    }

    bool flushBlock() {
        const size_t bs = buf_[0].size();
        if (bs == 0) return true;
        BitWriter bw;
        bw.putBits(0xFFF8u, 16);
        const bool fixed4096 = (bs == kBlockSize);
        bw.putBits(fixed4096 ? 0xCu : 0x7u, 4);  // 4096 or 16-bit (bs-1)
        const bool div10 = rate_ > 65535u;
        bw.putBits(div10 ? 0xEu : 0xDu, 4);     // 16-bit rate in Hz (0xD) or Hz/10 (0xE)
        bw.putBits(static_cast<uint32_t>(ch_ - 1), 4);
        bw.putBits(bps_ == 16 ? 0x4u : 0x6u, 3);
        bw.putBits(0, 1);
        putUtf8(bw, frame_idx_++);
        if (!fixed4096) bw.putBits(static_cast<uint32_t>(bs - 1), 16);
        bw.putBits(div10 ? (rate_ / 10u) : rate_, 16);
        const uint8_t hdrCrc = crc8(bw.bytes.data(), bw.bytes.size());
        bw.putBits(hdrCrc, 8);

        for (int c = 0; c < ch_; ++c) encodeSubframe(bw, buf_[static_cast<size_t>(c)], bps_);
        bw.alignByte();
        const uint16_t frmCrc = crc16(bw.bytes.data(), bw.bytes.size());
        bw.putBits(frmCrc, 16);

        const bool ok = std::fwrite(bw.bytes.data(), 1, bw.bytes.size(), f_) == bw.bytes.size();
        for (auto& c : buf_) c.clear();
        return ok;
    }

    FILE* f_ = nullptr;
    int ch_ = 0;
    int bps_ = 24;
    uint32_t rate_ = 48000;
    uint64_t frames_ = 0;
    uint64_t frame_idx_ = 0;
    std::vector<std::vector<int32_t>> buf_;
};

// ---------------------------------------------------------------------------------------- OGG Vorbis
class OggVorbisFile {
public:
    ~OggVorbisFile() { close(); }

    bool open(const std::string& path, int channels, double rate, Format) {
        close();
        if (channels < 1 || channels > 255 || !(rate > 0.0)) return false;
        f_ = std::fopen(path.c_str(), "wb");
        if (!f_) return false;
        ch_ = channels;
        frames_ = 0;

        vorbis_info_init(&vi_);
        if (vorbis_encode_init_vbr(&vi_, channels, static_cast<long>(std::lround(rate)), 0.6f) != 0) {
            vorbis_info_clear(&vi_);
            std::fclose(f_);
            f_ = nullptr;
            return false;
        }
        vorbis_comment_init(&vc_);
        vorbis_comment_add_tag(&vc_, "ENCODER", "pd-gramsci");
        vorbis_analysis_init(&vd_, &vi_);
        vorbis_block_init(&vd_, &vb_);
        ogg_stream_init(&os_, 0x4752414Du);
        active_ = true;

        ogg_packet hdr, hdr_comm, hdr_code;
        vorbis_analysis_headerout(&vd_, &vc_, &hdr, &hdr_comm, &hdr_code);
        ogg_stream_packetin(&os_, &hdr);
        ogg_stream_packetin(&os_, &hdr_comm);
        ogg_stream_packetin(&os_, &hdr_code);
        ogg_page og;
        while (ogg_stream_flush(&os_, &og) != 0) {
            if (!writePage(og)) { close(); return false; }
        }
        return true;
    }

    bool isOpen() const { return f_ != nullptr; }
    uint64_t frames() const { return frames_; }

    bool write(const float* interleaved, size_t frames) {
        if (!f_ || !active_) return false;
        if (frames == 0) return true;
        float** buf = vorbis_analysis_buffer(&vd_, static_cast<int>(frames));
        for (size_t i = 0; i < frames; ++i) {
            for (int c = 0; c < ch_; ++c) {
                const float x = interleaved[i * static_cast<size_t>(ch_) + static_cast<size_t>(c)];
                buf[c][i] = std::isfinite(x) ? x : 0.0f;
            }
        }
        vorbis_analysis_wrote(&vd_, static_cast<int>(frames));
        frames_ += frames;
        return drainBlocks();
    }

    bool close() {
        if (!f_) return true;
        bool ok = true;
        if (active_) {
            vorbis_analysis_wrote(&vd_, 0);
            ok = drainBlocks();
            ogg_stream_clear(&os_);
            vorbis_block_clear(&vb_);
            vorbis_dsp_clear(&vd_);
            vorbis_comment_clear(&vc_);
            vorbis_info_clear(&vi_);
            active_ = false;
        }
        ok = (std::fclose(f_) == 0) && ok;
        f_ = nullptr;
        return ok;
    }

private:
    bool writePage(const ogg_page& og) {
        return std::fwrite(og.header, 1, static_cast<size_t>(og.header_len), f_) == static_cast<size_t>(og.header_len) &&
               std::fwrite(og.body, 1, static_cast<size_t>(og.body_len), f_) == static_cast<size_t>(og.body_len);
    }

    bool drainBlocks() {
        ogg_packet op;
        ogg_page og;
        while (vorbis_analysis_blockout(&vd_, &vb_) == 1) {
            vorbis_analysis(&vb_, nullptr);
            vorbis_bitrate_addblock(&vb_);
            while (vorbis_bitrate_flushpacket(&vd_, &op)) {
                ogg_stream_packetin(&os_, &op);
                while (ogg_stream_pageout(&os_, &og) != 0) {
                    if (!writePage(og)) return false;
                }
            }
        }
        return true;
    }

    FILE* f_ = nullptr;
    int ch_ = 0;
    uint64_t frames_ = 0;
    bool active_ = false;
    ogg_stream_state os_{};
    vorbis_info vi_{};
    vorbis_comment vc_{};
    vorbis_dsp_state vd_{};
    vorbis_block vb_{};
};

// ---------------------------------------------------------------------------------------- Unified writer
class AudioOutFile {
public:
    bool open(const std::string& path, int channels, double rate, Format fmt, const adm::AdmScene* adm = nullptr) {
        close();
        kind_ = detectContainer(path);
        switch (kind_) {
            case Container::Aiff: return aiff_.open(path, channels, rate, fmt);
            case Container::Flac: return flac_.open(path, channels, rate, fmt);
            case Container::Ogg:  return ogg_.open(path, channels, rate, fmt);
            case Container::Wav:
            default:              return wav_.open(path, channels, rate, fmt, adm);
        }
    }
    bool isOpen() const {
        switch (kind_) {
            case Container::Aiff: return aiff_.isOpen();
            case Container::Flac: return flac_.isOpen();
            case Container::Ogg:  return ogg_.isOpen();
            default:              return wav_.isOpen();
        }
    }
    uint64_t frames() const {
        switch (kind_) {
            case Container::Aiff: return aiff_.frames();
            case Container::Flac: return flac_.frames();
            case Container::Ogg:  return ogg_.frames();
            default:              return wav_.frames();
        }
    }
    bool write(const float* interleaved, size_t frames) {
        switch (kind_) {
            case Container::Aiff: return aiff_.write(interleaved, frames);
            case Container::Flac: return flac_.write(interleaved, frames);
            case Container::Ogg:  return ogg_.write(interleaved, frames);
            default:              return wav_.write(interleaved, frames);
        }
    }
    // only WAV keeps a header that can be updated while recording
    bool checkpoint() { return kind_ != Container::Wav || wav_.checkpoint(); }
    bool close() {
        switch (kind_) {
            case Container::Aiff: return aiff_.close();
            case Container::Flac: return flac_.close();
            case Container::Ogg:  return ogg_.close();
            default:              return wav_.close();
        }
    }

private:
    Container kind_ = Container::Wav;
    WavFile wav_;
    AiffFile aiff_;
    FlacFile flac_;
    OggVorbisFile ogg_;
};

// ---------------------------------------------------------------------------------------- names
// Adds ".wav" when there is no known extension (.wav, .aif/.aiff, .flac, .ogg)
inline std::string withExtension(const std::string& name) {
    std::string ext = std::filesystem::path(name).extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".wav" || ext == ".wave" || ext == ".aif" || ext == ".aiff" || ext == ".aifc" ||
        ext == ".flac" || ext == ".ogg" || ext == ".oga") {
        return name;
    }
    return name + ".wav";
}

// folder (empty: baseDir) + name. Absolute names ignore the folder. A relative folder is relative to baseDir.
inline std::string joinPath(const std::string& baseDir, const std::string& folder, const std::string& name) {
    namespace fs = std::filesystem;
    fs::path n(withExtension(name));
    if (n.is_absolute()) return n.string();
    fs::path dir = folder.empty() ? fs::path(baseDir) : fs::path(folder);
    if (!dir.empty() && !dir.is_absolute() && !folder.empty()) dir = fs::path(baseDir) / dir;
    return (dir / n).string();
}

// Creates the folder if needed; with overwrite == false, "name.wav" becomes "name-1.wav", "name-2.wav"...
inline std::string uniquePath(const std::string& path, bool overwrite) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p(path);
    if (!p.parent_path().empty()) fs::create_directories(p.parent_path(), ec);
    if (overwrite || !fs::exists(p, ec)) return p.string();
    const fs::path stem = p.stem(), ext = p.extension(), dir = p.parent_path();
    for (int i = 1; i < 100000; ++i) {
        fs::path q = dir / (stem.string() + "-" + std::to_string(i) + ext.string());
        if (!fs::exists(q, ec)) return q.string();
    }
    return p.string();
}

// ---------------------------------------------------------------------------------------- disk stream
class DiskStream {
public:
    ~DiskStream() { finish(); }

    // Pd thread. Opens the file and starts the writer thread. `seconds` is the room of the ring
    bool start(const std::string& path, int channels, double rate, Format fmt, double seconds = 4.0) {
        finish();
        if (!file_.open(path, channels, rate, fmt)) return false;
        path_ = path;
        ch_ = channels;
        rate_ = rate;
        const size_t frames = static_cast<size_t>(std::max(4096.0, rate * std::clamp(seconds, 0.0, 60.0)));
        size_t cap = 1;
        while (cap < frames * static_cast<size_t>(channels)) cap <<= 1;
        ring_.assign(cap, 0.0f);
        mask_ = cap - 1;
        head_.store(0);
        tail_.store(0);
        overruns_.store(0);
        dropped_.store(0);
        lastGapAt_.store(0);
        pending_.store(0);
        gapHead_.store(0);
        gapTail_.store(0);
        written_.store(0);
        failed_.store(false);
        stop_.store(false);
        done_.store(false);
        active_.store(true, std::memory_order_release);
        thread_ = std::thread([this] { run(); });
        return true;
    }

    // Audio thread: `n` frames from channel-major blocks (`chans[c][i]`; null channel = silence)
    void push(const float* const* chans, int nch, int n) {
        if (!active_.load(std::memory_order_acquire)) return;
        const size_t need = static_cast<size_t>(n) * static_cast<size_t>(ch_);
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t tail = tail_.load(std::memory_order_acquire);
        if (ring_.size() - (head - tail) < need) {      // the disk is behind: remember how much was lost
            overruns_.fetch_add(1, std::memory_order_relaxed);
            dropped_.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
            pending_.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
            return;
        }
        if (pending_.load(std::memory_order_relaxed)) {  // the silence goes right before this block
            const size_t g = gapHead_.load(std::memory_order_relaxed);
            if (g - gapTail_.load(std::memory_order_acquire) < kGaps) {
                gaps_[g % kGaps] = {head, pending_.exchange(0, std::memory_order_relaxed)};
                gapHead_.store(g + 1, std::memory_order_release);
            }
        }
        size_t w = head;
        for (int i = 0; i < n; ++i)
            for (int c = 0; c < ch_; ++c)
                ring_[(w++) & mask_] = (c < nch && chans[c]) ? chans[c][i] : 0.0f;
        head_.store(head + need, std::memory_order_release);
    }

    // Pd thread. Asks the writer to drain and close; finished() turns true when it is done
    void requestStop() {
        active_.store(false, std::memory_order_release);
        stop_.store(true, std::memory_order_release);
    }
    bool running() const { return thread_.joinable() && !done_.load(std::memory_order_acquire); }
    bool active() const { return active_.load(std::memory_order_acquire); }
    bool finished() const { return thread_.joinable() && done_.load(std::memory_order_acquire); }
    // Joins the thread (after finished()) or stops and waits
    void finish() {
        if (!thread_.joinable()) return;
        requestStop();
        thread_.join();
    }

    const std::string& path() const { return path_; }
    int channels() const { return ch_; }
    uint64_t frames() const { return written_.load(); }
    uint32_t overruns() const { return overruns_.load(); }
    uint64_t droppedFrames() const { return dropped_.load(); }
    // frame of the file where the latest silence was inserted
    uint64_t lastGapFrame() const { return lastGapAt_.load(); }
    bool failed() const { return failed_.load(); }
    double ms() const { return rate_ > 0 ? 1000.0 * static_cast<double>(frames()) / rate_ : 0.0; }

private:
    static constexpr size_t kGaps = 64;
    struct Gap { size_t at = 0; uint64_t frames = 0; };   // `at` counts the samples of the ring

    void writeSilence(std::vector<float>& chunk, uint64_t frames) {
        if (!frames) return;
        lastGapAt_.store(file_.frames());
        const size_t room = chunk.size() / static_cast<size_t>(ch_);
        std::fill(chunk.begin(), chunk.end(), 0.0f);
        while (frames) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(frames, room));
            if (!file_.write(chunk.data(), n)) { failed_.store(true); return; }
            frames -= n;
        }
        written_.store(file_.frames());
    }

    void run() {
        std::vector<float> chunk(4096 * static_cast<size_t>(std::max(1, ch_)));
        auto saved = std::chrono::steady_clock::now();
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now - saved >= std::chrono::seconds(2)) {
                saved = now;
                if (file_.frames() && !file_.checkpoint()) failed_.store(true);
            }
            const size_t head = head_.load(std::memory_order_acquire);
            const size_t tail = tail_.load(std::memory_order_relaxed);
            size_t limit = head;
            const size_t g = gapTail_.load(std::memory_order_relaxed);
            if (g != gapHead_.load(std::memory_order_acquire)) {
                const Gap gap = gaps_[g % kGaps];
                if (gap.at <= tail) {
                    writeSilence(chunk, gap.frames);
                    gapTail_.store(g + 1, std::memory_order_release);
                    continue;
                }
                limit = std::min(head, gap.at);
            }
            if (limit == tail) {
                if (stop_.load(std::memory_order_acquire) && head_.load(std::memory_order_acquire) == tail &&
                    gapTail_.load() == gapHead_.load(std::memory_order_acquire))
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }
            const size_t frames = std::min((limit - tail) / static_cast<size_t>(ch_), chunk.size() / static_cast<size_t>(ch_));
            if (frames == 0) { tail_.store(limit, std::memory_order_release); continue; }
            for (size_t i = 0; i < frames * static_cast<size_t>(ch_); ++i) chunk[i] = ring_[(tail + i) & mask_];
            tail_.store(tail + frames * static_cast<size_t>(ch_), std::memory_order_release);
            if (!file_.write(chunk.data(), frames)) failed_.store(true);
            written_.store(file_.frames());
        }
        writeSilence(chunk, pending_.exchange(0));        // lost right before the stop
        if (!file_.close()) failed_.store(true);
        done_.store(true, std::memory_order_release);
    }

    AudioOutFile file_;
    std::thread thread_;
    std::vector<float> ring_;
    size_t mask_ = 0;
    std::atomic<size_t> head_{0}, tail_{0};
    std::atomic<bool> active_{false}, stop_{false}, done_{false}, failed_{false};
    std::atomic<uint32_t> overruns_{0};
    std::atomic<uint64_t> written_{0}, dropped_{0}, pending_{0}, lastGapAt_{0};
    Gap gaps_[kGaps];
    std::atomic<size_t> gapHead_{0}, gapTail_{0};
    std::string path_;
    int ch_ = 1;
    double rate_ = 48000.0;
};

// ---------------------------------------------------------------------------------------- one-shot jobs
struct WriteResult {
    std::string path;
    int channels = 0;
    uint64_t frames = 0;
    double ms = 0.0;
    bool ok = false;
};

// Writes copies of channel data (channel-major) on a thread of its own; poll() from the Pd thread
class WriteJobs {
public:
    ~WriteJobs() {
        for (auto& j : jobs_) if (j->th.joinable()) j->th.join();
    }

    void start(const std::string& path, std::vector<std::vector<float>> data, double rate, Format fmt,
               const adm::AdmScene* adm = nullptr) {
        auto job = std::make_unique<Job>();
        job->res.path = path;
        job->res.channels = static_cast<int>(data.size());
        job->res.frames = data.empty() ? 0 : data[0].size();
        job->res.ms = rate > 0 ? 1000.0 * static_cast<double>(job->res.frames) / rate : 0.0;
        adm::AdmScene admCopy = adm ? *adm : adm::AdmScene{};
        Job* j = job.get();
        job->th = std::thread([j, d = std::move(data), rate, fmt, admCopy = std::move(admCopy)]() mutable {
            AudioOutFile f;
            bool ok = !d.empty() && f.open(j->res.path, static_cast<int>(d.size()), rate, fmt, admCopy.empty() ? nullptr : &admCopy);
            if (ok) {
                const size_t frames = d[0].size();
                std::vector<float> inter(8192 * d.size());
                for (size_t at = 0; ok && at < frames; at += 8192) {
                    const size_t n = std::min<size_t>(8192, frames - at);
                    for (size_t i = 0; i < n; ++i)
                        for (size_t c = 0; c < d.size(); ++c) inter[i * d.size() + c] = d[c][at + i];
                    ok = f.write(inter.data(), n);
                }
                ok = f.close() && ok;
            }
            j->res.ok = ok;
            j->done.store(true, std::memory_order_release);
        });
        jobs_.push_back(std::move(job));
    }

    // Pd thread: results of the jobs that finished since the last call
    std::vector<WriteResult> poll() {
        std::vector<WriteResult> out;
        for (auto it = jobs_.begin(); it != jobs_.end();) {
            if ((*it)->done.load(std::memory_order_acquire)) {
                (*it)->th.join();
                out.push_back((*it)->res);
                it = jobs_.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }
    bool busy() const { return !jobs_.empty(); }

private:
    struct Job {
        std::thread th;
        std::atomic<bool> done{false};
        WriteResult res;
    };
    std::vector<std::unique_ptr<Job>> jobs_;
};

}  // namespace wavwrite
}  // namespace gramsci

#endif
