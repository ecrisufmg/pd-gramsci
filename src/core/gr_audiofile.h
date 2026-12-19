/**
 * @file gr_audiofile.h
 * @brief Portable multichannel audio file decoder (WAV, AIFF/AIFC, FLAC, OGG Vorbis, MP3, plus macOS ExtAudioFile fallback).
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gr_adm.h"

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#include "../third_party/dr_libs/dr_flac.h"

#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#include "../third_party/dr_libs/dr_mp3.h"

#define STB_VORBIS_HEADER_ONLY
#include "../third_party/stb/stb_vorbis.c"

namespace gramsci {
namespace audiofile {

namespace detail {

inline uint16_t rdU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
inline uint32_t rdU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24));
}
inline uint16_t rdU16BE(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
inline uint32_t rdU32BE(const uint8_t* p) {
    return static_cast<uint32_t>((p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
}

inline double rdExtended80BE(const uint8_t* p) {
    const int sign = (p[0] & 0x80) ? -1 : 1;
    const int expon = ((p[0] & 0x7F) << 8) | p[1];
    const uint32_t hiMant = rdU32BE(p + 2);
    const uint32_t loMant = rdU32BE(p + 6);
    if (expon == 0 && hiMant == 0 && loMant == 0) return 0.0;
    if (expon == 0x7FFF) return 0.0;
    const int e = expon - 16383;
    const double f = std::ldexp(static_cast<double>(hiMant), e - 31) +
                     std::ldexp(static_cast<double>(loMant), e - 63);
    return sign * f;
}

inline bool readAllBytes(const std::string& path, std::vector<uint8_t>& out, size_t maxBytes = (512u << 20)) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    const long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || static_cast<size_t>(sz) > maxBytes) {
        std::fclose(fp);
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    const size_t got = std::fread(out.data(), 1, out.size(), fp);
    std::fclose(fp);
    if (got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

inline bool deinterleave(const float* interleaved, size_t frames, int fileChans, int maxChans,
                         std::vector<std::vector<float>>& outData, int& outChans, int& outFrames) {
    if (!interleaved || frames == 0 || fileChans <= 0) return false;
    outChans = std::min(fileChans, maxChans);
    outFrames = static_cast<int>(std::min<size_t>(frames, static_cast<size_t>(1 << 29)));
    outData.assign(static_cast<size_t>(outChans), std::vector<float>(static_cast<size_t>(outFrames), 0.0f));
    for (int i = 0; i < outFrames; ++i) {
        const float* row = interleaved + static_cast<size_t>(i) * static_cast<size_t>(fileChans);
        for (int c = 0; c < outChans; ++c) {
            const float v = row[c];
            outData[static_cast<size_t>(c)][static_cast<size_t>(i)] = std::isfinite(v) ? v : 0.0f;
        }
    }
    return true;
}

inline bool loadWavMemory(const std::vector<uint8_t>& bytes, int& outChans, int& outFrames,
                          std::vector<std::vector<float>>& outData, float& outSr, int maxChans,
                          adm::AdmScene* outAdm = nullptr) {
    if (bytes.size() < 44) return false;
    const bool isRiff = std::memcmp(bytes.data(), "RIFF", 4) == 0;
    const bool isRf64 = std::memcmp(bytes.data(), "RF64", 4) == 0;
    if ((!isRiff && !isRf64) || std::memcmp(bytes.data() + 8, "WAVE", 4) != 0) {
        return false;
    }
    uint16_t audioFmt = 0, numChans = 0, bits = 0;
    uint32_t rate = 0;
    uint64_t ds64DataSize = 0;
    size_t dataOff = 0;
    uint64_t dataLen = 0;
    for (size_t o = 12; o + 8 <= bytes.size();) {
        const uint32_t len32 = rdU32LE(bytes.data() + o + 4);
        const size_t body = o + 8;
        if (body > bytes.size()) break;
        uint64_t len = len32;
        if (isRf64 && len32 == 0xFFFFFFFFu && std::memcmp(bytes.data() + o, "data", 4) == 0 && ds64DataSize > 0) {
            len = ds64DataSize;
        }
        const uint64_t avail = std::min<uint64_t>(len, bytes.size() - body);
        if (std::memcmp(bytes.data() + o, "ds64", 4) == 0 && avail >= 16) {
            ds64DataSize = static_cast<uint64_t>(rdU32LE(bytes.data() + body + 8)) |
                           (static_cast<uint64_t>(rdU32LE(bytes.data() + body + 12)) << 32);
        } else if (std::memcmp(bytes.data() + o, "fmt ", 4) == 0 && avail >= 16) {
            audioFmt = rdU16LE(bytes.data() + body);
            numChans = rdU16LE(bytes.data() + body + 2);
            rate = rdU32LE(bytes.data() + body + 4);
            bits = rdU16LE(bytes.data() + body + 14);
            if (audioFmt == 0xFFFE && avail >= 26) {
                audioFmt = rdU16LE(bytes.data() + body + 24);
            }
        } else if (std::memcmp(bytes.data() + o, "data", 4) == 0) {
            dataOff = body;
            dataLen = avail;
        }
        const uint64_t adv = len + (len & 1ULL);
        if (body + adv < body || body + adv > bytes.size()) break;
        o = static_cast<size_t>(body + adv);
    }
    if (outAdm) adm::parseAdmFromWavMemory(bytes, *outAdm);
    const bool pcm = (audioFmt == 1) && (bits == 8 || bits == 16 || bits == 24 || bits == 32);
    const bool flt = (audioFmt == 3) && (bits == 32 || bits == 64);
    if (!dataOff || numChans == 0 || numChans > 1024 || rate == 0 || (!pcm && !flt)) return false;

    const size_t bps = bits / 8;
    const size_t bpf = bps * numChans;
    if (bpf == 0) return false;
    const size_t frames = dataLen / bpf;
    if (frames == 0) return false;

    outSr = static_cast<float>(rate);
    outChans = std::min<int>(numChans, maxChans);
    outFrames = static_cast<int>(std::min<size_t>(frames, static_cast<size_t>(1 << 29)));
    outData.assign(static_cast<size_t>(outChans), std::vector<float>(static_cast<size_t>(outFrames), 0.0f));

    const uint8_t* base = bytes.data() + dataOff;
    for (int i = 0; i < outFrames; ++i) {
        const uint8_t* row = base + static_cast<size_t>(i) * bpf;
        for (int c = 0; c < outChans; ++c) {
            const uint8_t* p = row + static_cast<size_t>(c) * bps;
            float v = 0.0f;
            if (flt && bits == 32) {
                std::memcpy(&v, p, 4);
            } else if (flt && bits == 64) {
                double d = 0.0;
                std::memcpy(&d, p, 8);
                v = static_cast<float>(d);
            } else if (bits == 8) {
                v = (static_cast<int>(p[0]) - 128) / 128.0f;
            } else if (bits == 16) {
                const int16_t s = static_cast<int16_t>(rdU16LE(p));
                v = static_cast<float>(s) / 32768.0f;
            } else if (bits == 24) {
                const int32_t s = static_cast<int32_t>((static_cast<uint32_t>(p[2]) << 24) |
                                                       (static_cast<uint32_t>(p[1]) << 16) |
                                                       (static_cast<uint32_t>(p[0]) << 8));
                v = static_cast<float>(s >> 8) / 8388608.0f;
            } else if (bits == 32) {
                const int32_t s = static_cast<int32_t>(rdU32LE(p));
                v = static_cast<float>(static_cast<double>(s) / 2147483648.0);
            }
            outData[static_cast<size_t>(c)][static_cast<size_t>(i)] = std::isfinite(v) ? v : 0.0f;
        }
    }
    return true;
}

inline bool loadAiffMemory(const std::vector<uint8_t>& bytes, int& outChans, int& outFrames,
                           std::vector<std::vector<float>>& outData, float& outSr, int maxChans) {
    if (bytes.size() < 40 || std::memcmp(bytes.data(), "FORM", 4) != 0) return false;
    const bool isAiff = std::memcmp(bytes.data() + 8, "AIFF", 4) == 0;
    const bool isAifc = std::memcmp(bytes.data() + 8, "AIFC", 4) == 0;
    if (!isAiff && !isAifc) return false;

    uint16_t numChans = 0, bits = 0;
    uint32_t numSampleFrames = 0;
    double rate = 0.0;
    char comp[4] = {'N', 'O', 'N', 'E'};
    size_t ssndOff = 0, ssndLen = 0;

    for (size_t o = 12; o + 8 <= bytes.size();) {
        const uint32_t len = rdU32BE(bytes.data() + o + 4);
        const size_t body = o + 8;
        if (body > bytes.size()) break;
        const size_t avail = std::min<size_t>(len, bytes.size() - body);
        if (std::memcmp(bytes.data() + o, "COMM", 4) == 0 && avail >= 18) {
            numChans = rdU16BE(bytes.data() + body);
            numSampleFrames = rdU32BE(bytes.data() + body + 2);
            bits = rdU16BE(bytes.data() + body + 6);
            rate = rdExtended80BE(bytes.data() + body + 8);
            if (isAifc && avail >= 22) std::memcpy(comp, bytes.data() + body + 18, 4);
        } else if (std::memcmp(bytes.data() + o, "SSND", 4) == 0 && avail >= 8) {
            const uint32_t offset = rdU32BE(bytes.data() + body);
            if (8 + static_cast<size_t>(offset) <= avail) {
                ssndOff = body + 8 + offset;
                ssndLen = avail - (8 + offset);
            }
        }
        o = body + len + (len & 1u);
    }
    if (!ssndOff || numChans == 0 || numChans > 1024 || !(rate > 0.0) || numSampleFrames == 0) return false;

    const bool noneBE = std::memcmp(comp, "NONE", 4) == 0;
    const bool sowtLE = std::memcmp(comp, "sowt", 4) == 0;
    const bool flt32 = (std::memcmp(comp, "fl32", 4) == 0 || std::memcmp(comp, "FL32", 4) == 0) && bits == 32;
    const bool flt64 = (std::memcmp(comp, "fl64", 4) == 0 || std::memcmp(comp, "FL64", 4) == 0) && bits == 64;
    const bool pcm = (noneBE || sowtLE) && (bits == 8 || bits == 16 || bits == 24 || bits == 32);
    if (!pcm && !flt32 && !flt64) return false;

    const size_t bps = bits / 8;
    const size_t bpf = bps * numChans;
    if (bpf == 0) return false;
    const size_t frames = std::min<size_t>(numSampleFrames, ssndLen / bpf);
    if (frames == 0) return false;

    outSr = static_cast<float>(rate);
    outChans = std::min<int>(numChans, maxChans);
    outFrames = static_cast<int>(std::min<size_t>(frames, static_cast<size_t>(1 << 29)));
    outData.assign(static_cast<size_t>(outChans), std::vector<float>(static_cast<size_t>(outFrames), 0.0f));

    const uint8_t* base = bytes.data() + ssndOff;
    for (int i = 0; i < outFrames; ++i) {
        const uint8_t* row = base + static_cast<size_t>(i) * bpf;
        for (int c = 0; c < outChans; ++c) {
            const uint8_t* p = row + static_cast<size_t>(c) * bps;
            float v = 0.0f;
            if (flt32) {
                const uint32_t u = rdU32BE(p);
                std::memcpy(&v, &u, 4);
            } else if (flt64) {
                const uint64_t u = (static_cast<uint64_t>(rdU32BE(p)) << 32) | rdU32BE(p + 4);
                double d = 0.0;
                std::memcpy(&d, &u, 8);
                v = static_cast<float>(d);
            } else if (bits == 8) {
                v = static_cast<float>(static_cast<int8_t>(p[0])) / 128.0f;
            } else if (bits == 16) {
                const int16_t s = static_cast<int16_t>(sowtLE ? rdU16LE(p) : rdU16BE(p));
                v = static_cast<float>(s) / 32768.0f;
            } else if (bits == 24) {
                const uint32_t u = sowtLE
                    ? ((static_cast<uint32_t>(p[2]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[0]) << 8))
                    : ((static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8));
                v = static_cast<float>(static_cast<int32_t>(u) >> 8) / 8388608.0f;
            } else if (bits == 32) {
                const int32_t s = static_cast<int32_t>(sowtLE ? rdU32LE(p) : rdU32BE(p));
                v = static_cast<float>(static_cast<double>(s) / 2147483648.0);
            }
            outData[static_cast<size_t>(c)][static_cast<size_t>(i)] = std::isfinite(v) ? v : 0.0f;
        }
    }
    return true;
}

}  // namespace detail

inline bool loadAudioFileMultichannel(const std::string& path,
                                      int& outChans,
                                      int& outFrames,
                                      std::vector<std::vector<float>>& outData,
                                      float& outSr,
                                      int maxChans = 128,
                                      adm::AdmScene* outAdm = nullptr) {
    outChans = 0;
    outFrames = 0;
    outData.clear();
    outSr = 48000.0f;
    if (outAdm) outAdm->clear();

    std::vector<uint8_t> bytes;
    if (detail::readAllBytes(path, bytes) && bytes.size() >= 12) {
        if (std::memcmp(bytes.data(), "fLaC", 4) == 0) {
            unsigned int ch = 0, sr = 0;
            drflac_uint64 frames = 0;
            float* pcm = drflac_open_memory_and_read_pcm_frames_f32(bytes.data(), bytes.size(), &ch, &sr, &frames, nullptr);
            if (pcm) {
                outSr = sr > 0 ? static_cast<float>(sr) : 48000.0f;
                const bool ok = detail::deinterleave(pcm, static_cast<size_t>(frames), static_cast<int>(ch), maxChans, outData, outChans, outFrames);
                drflac_free(pcm, nullptr);
                if (ok) return true;
            }
        } else if (std::memcmp(bytes.data(), "OggS", 4) == 0) {
            int ch = 0, sr = 0;
            short* pcm = nullptr;
            const int frames = stb_vorbis_decode_memory(bytes.data(), static_cast<int>(bytes.size()), &ch, &sr, &pcm);
            if (frames > 0 && pcm && ch > 0) {
                outSr = sr > 0 ? static_cast<float>(sr) : 48000.0f;
                outChans = std::min(ch, maxChans);
                outFrames = frames;
                outData.assign(static_cast<size_t>(outChans), std::vector<float>(static_cast<size_t>(outFrames), 0.0f));
                for (int i = 0; i < outFrames; ++i) {
                    const short* row = pcm + static_cast<size_t>(i) * static_cast<size_t>(ch);
                    for (int c = 0; c < outChans; ++c) {
                        outData[static_cast<size_t>(c)][static_cast<size_t>(i)] = static_cast<float>(row[c]) / 32768.0f;
                    }
                }
                std::free(pcm);
                return true;
            }
            if (pcm) std::free(pcm);
        } else if ((std::memcmp(bytes.data(), "RIFF", 4) == 0 || std::memcmp(bytes.data(), "RF64", 4) == 0) &&
                   std::memcmp(bytes.data() + 8, "WAVE", 4) == 0) {
            if (detail::loadWavMemory(bytes, outChans, outFrames, outData, outSr, maxChans, outAdm)) return true;
        } else if (std::memcmp(bytes.data(), "FORM", 4) == 0) {
            if (detail::loadAiffMemory(bytes, outChans, outFrames, outData, outSr, maxChans)) return true;
        } else {
            // Try MP3 (ID3 or MPEG frame sync)
            drmp3_config cfg{};
            drmp3_uint64 frames = 0;
            float* pcm = drmp3_open_memory_and_read_pcm_frames_f32(bytes.data(), bytes.size(), &cfg, &frames, nullptr);
            if (pcm && frames > 0 && cfg.channels > 0) {
                outSr = cfg.sampleRate > 0 ? static_cast<float>(cfg.sampleRate) : 48000.0f;
                const bool ok = detail::deinterleave(pcm, static_cast<size_t>(frames), static_cast<int>(cfg.channels), maxChans, outData, outChans, outFrames);
                drmp3_free(pcm, nullptr);
                if (ok) return true;
            }
            if (pcm) drmp3_free(pcm, nullptr);
        }
    }

#ifdef __APPLE__
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(path.c_str()),
        static_cast<CFIndex>(path.size()),
        false);
    if (url) {
        ExtAudioFileRef af = nullptr;
        OSStatus err = ExtAudioFileOpenURL(url, &af);
        CFRelease(url);
        if (err == noErr && af) {
            AudioStreamBasicDescription fileFmt{};
            UInt32 propSize = sizeof(fileFmt);
            ExtAudioFileGetProperty(af, kExtAudioFileProperty_FileDataFormat, &propSize, &fileFmt);

            SInt64 totalFrames = 0;
            propSize = sizeof(totalFrames);
            ExtAudioFileGetProperty(af, kExtAudioFileProperty_FileLengthFrames, &propSize, &totalFrames);

            const UInt32 chans = fileFmt.mChannelsPerFrame;
            if (totalFrames > 0 && fileFmt.mSampleRate > 0 && chans >= 1 && chans <= 1024 &&
                totalFrames <= (static_cast<SInt64>(1) << 28) / static_cast<SInt64>(chans)) {
                AudioStreamBasicDescription clientFmt{};
                clientFmt.mSampleRate       = fileFmt.mSampleRate;
                clientFmt.mFormatID         = kAudioFormatLinearPCM;
                clientFmt.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
                clientFmt.mBitsPerChannel   = 32;
                clientFmt.mChannelsPerFrame = chans;
                clientFmt.mFramesPerPacket  = 1;
                clientFmt.mBytesPerFrame    = 4 * chans;
                clientFmt.mBytesPerPacket   = 4 * chans;

                err = ExtAudioFileSetProperty(af, kExtAudioFileProperty_ClientDataFormat, sizeof(clientFmt), &clientFmt);
                std::vector<float> interleaved(static_cast<size_t>(totalFrames) * chans);
                UInt32 framesRead = 0;
                while (err == noErr && framesRead < static_cast<UInt32>(totalFrames)) {
                    UInt32 frames = std::min<UInt32>(static_cast<UInt32>(totalFrames) - framesRead, 65536);
                    AudioBufferList abl{};
                    abl.mNumberBuffers = 1;
                    abl.mBuffers[0].mNumberChannels = chans;
                    abl.mBuffers[0].mDataByteSize = static_cast<UInt32>(frames * chans * sizeof(float));
                    abl.mBuffers[0].mData = interleaved.data() + static_cast<size_t>(framesRead) * chans;
                    err = ExtAudioFileRead(af, &frames, &abl);
                    if (frames == 0) break;
                    if (err == noErr) framesRead += frames;
                }
                ExtAudioFileDispose(af);
                if (framesRead > 0) {
                    outSr = static_cast<float>(fileFmt.mSampleRate);
                    return detail::deinterleave(interleaved.data(), framesRead, static_cast<int>(chans), maxChans, outData, outChans, outFrames);
                }
            } else {
                ExtAudioFileDispose(af);
            }
        }
    }
#endif

    return false;
}

}  // namespace audiofile
}  // namespace gramsci
