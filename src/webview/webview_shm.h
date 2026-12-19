// Shared memory segment between webview_host and the [webview] external.
// Layout: [WebViewShmHeader][slot 0: BGRA8888][slot 1: BGRA8888][audio from the page][audio to the page]
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

static constexpr uint32_t GRAMSCI_WEBVIEW_SHM_MAGIC = 0x47575631; // "GWV1"
static constexpr uint32_t GRAMSCI_WEBVIEW_MAX_W = 3840;
static constexpr uint32_t GRAMSCI_WEBVIEW_MAX_H = 2160;

struct alignas(64) WebViewShmHeader {
    uint32_t magic;                // GRAMSCI_WEBVIEW_SHM_MAGIC
    uint32_t width;                // width of the published frame
    uint32_t height;               // height of the published frame
    uint32_t stride;               // width * 4
    uint32_t active_slot;          // slot (0 or 1) holding the published frame
    std::atomic<uint32_t> seq;     // incremented by the host on every new frame
    std::atomic<uint32_t> ack_seq; // updated by the external after consuming
    uint64_t frame_hash;           // 64-bit FNV-1a of the frame pixels
};

static constexpr size_t GRAMSCI_WEBVIEW_SLOT_BYTES =
    size_t(GRAMSCI_WEBVIEW_MAX_W) * GRAMSCI_WEBVIEW_MAX_H * 4;
// Page audio (@out N, @in N): one ring per direction, each with a single writer and a single reader.
static constexpr uint32_t GRAMSCI_WEBVIEW_AUDIO_FRAMES = 1u << 15;   // power of two, 0.68 s at 48 kHz
static constexpr uint32_t GRAMSCI_WEBVIEW_AUDIO_CHANNELS = 32;

struct alignas(64) WebViewAudioRing {
    std::atomic<uint64_t> written;   // total frames written
    std::atomic<uint32_t> rate;      // sample rate of the writer (0 = nothing yet)
    std::atomic<uint32_t> channels;  // interleaved channels in data
    float data[GRAMSCI_WEBVIEW_AUDIO_FRAMES * GRAMSCI_WEBVIEW_AUDIO_CHANNELS];
};

static constexpr size_t GRAMSCI_WEBVIEW_AUDIO_OFFSET =
    sizeof(WebViewShmHeader) + 2 * GRAMSCI_WEBVIEW_SLOT_BYTES;
static constexpr size_t GRAMSCI_WEBVIEW_SHM_BYTES = GRAMSCI_WEBVIEW_AUDIO_OFFSET + 2 * sizeof(WebViewAudioRing);

// ring 0: page to Pure Data, ring 1: Pure Data to page
inline WebViewAudioRing* webviewShmAudio(void* base, int ring) {
    return reinterpret_cast<WebViewAudioRing*>(static_cast<uint8_t*>(base) + GRAMSCI_WEBVIEW_AUDIO_OFFSET) + ring;
}

inline uint8_t* webviewShmPixels(void* base, uint32_t slot) {
    return static_cast<uint8_t*>(base) + sizeof(WebViewShmHeader) +
           size_t(slot & 1) * GRAMSCI_WEBVIEW_SLOT_BYTES;
}

// FNV-1a hash over 64-bit words, 16-byte stride.
inline uint64_t webviewHashPixels(const void* px, size_t bytes) {
    uint64_t h = 14695981039346656037ULL;
    const uint64_t* p = static_cast<const uint64_t*>(px);
    const size_t n = bytes / 8;
    for (size_t i = 0; i < n; i += 2) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}
