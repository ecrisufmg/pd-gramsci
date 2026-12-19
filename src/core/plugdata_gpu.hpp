// plugdata_gpu.hpp - sends BGRA pixels straight to the texture of a graphical
// object in PlugData (C++17, header only). The text below is about macOS; on
// Windows and Linux only the public API applies, served by plugdata_image*.hpp.
//
// Idea: PlugData (v0.9.3) keeps, for each graphical object registered through
// plugdata_register_class (LuaObject), one NanoVG/Metal framebuffer per layer
// (LuaObject::framebuffers[layer]). If we paint layer 0 once (so that PlugData
// creates the framebuffer) and then replace the contents of the texture with
// nvgUpdateImage, the object shows the pixels sent as a single textured quad,
// with no vector primitives and no helper [pic].
//
// Since PlugData exports neither these symbols nor the LuaObject class,
// everything is resolved at run time:
//   * local symbols of the PlugData executable (_nvgUpdateImage and
//     LuaObject::allDrawTargets) through LC_SYMTAB of the Mach-O image in memory,
//     located with dladdr from hdr.gfx.plugdata_draw_callback;
//   * internal layout (ankerl map, SmallArray, segmented_map, NVGFramebuffer)
//     read at offsets checked in the v0.9.3 binary (arm64 and x86_64);
//   * every read of PlugData memory goes through vm_read_overwrite: an invalid
//     pointer or a different layout results in "false", never in a segmentation
//     fault.
//
// ON BY DEFAULT: GRAMSCI_PLUGDATA_GPU=0 in the environment turns it off.
// What is described here holds up to PlugData 0.9.3; from 0.9.4 on the public API of this file is
// served by plugdata_image.hpp.
//
// Threads:
//   * plugdataUploadBGRA / plugdataEnsureFramebuffer / plugdataTextureSize:
//     call ONLY from the Pd thread (the same one that calls plugdata_draw_callback
//     for layers 1/2; they use gensym and produce into PlugData's SPSC queue).
//   * nvgUpdateImage itself does NOT run on the Pd thread: PlugData renders on the
//     message thread (main thread on macOS; VBlankAttachment) and the
//     Metal/NanoVG context is not thread safe. The pixels are copied (the last
//     frame wins) and the texture swap is dispatched to the main queue, between
//     two PlugData frames. The lookup in PlugData's internal map (which only the
//     GUI thread changes) also happens there.
//
// Size: the framebuffer of layer 0 has ceil(width*zoom*pixelScale) x
// ceil(height*zoom*pixelScale) pixels (retina: pixelScale 2; the patch zoom
// multiplies). nvgUpdateImage always writes the whole texture, so the buffer
// sent must have exactly this size. Use plugdataTextureSize() to know the
// current size and render the host at it (devicePixelRatio =
// texW / logical_width); there is no resampling here.

#pragma once

#include <cstddef>
#include <cstdint>

#if defined(_WIN32) || defined(__linux__)

// Windows and Linux: PlugData 0.9.4+ only
#if defined(_WIN32)
#include "plugdata_image_win.hpp"
#else
#include "plugdata_image.hpp"
#endif

namespace gramsci {
inline bool plugdataGpuEnabled() { return isPlugDataLuaHost() && pdimg::available(); }
inline void plugdataRelease(void* hdr) { if (isPlugDataLuaHost()) pdimg::release(hdr); }
inline bool plugdataEnsureFramebuffer(void*) { return false; }
inline bool plugdataTextureSize(void* hdr, int* w, int* h) { return isPlugDataLuaHost() && pdimg::textureSize(hdr, w, h); }
inline bool plugdataUploadBGRA(void* hdr, const uint8_t* bgra, int w, int h) {
    return isPlugDataLuaHost() && pdimg::upload(hdr, bgra, w, h);
}
}  // namespace gramsci

#elif !defined(__APPLE__) || !(defined(__arm64__) || defined(__x86_64__))

namespace gramsci {
inline bool plugdataUploadBGRA(void*, const uint8_t*, int, int) { return false; }
inline bool plugdataEnsureFramebuffer(void*) { return false; }
inline bool plugdataTextureSize(void*, int*, int*) { return false; }
inline bool plugdataGpuEnabled() { return false; }
inline void plugdataRelease(void*) {}
}  // namespace gramsci

#else

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <dispatch/dispatch.h>
#include <dlfcn.h>

#include "gr_host.hpp"
#include "m_pd.h"
#include "plugdata_image.hpp"

namespace gramsci {
namespace pdgpu {

using macho::rd;
using macho::rdT;
using macho::findSymbols;

// ---------------------------------------------------------------------------
// Offsets checked by disassembling PlugData 0.9.3 (LuaObject::render and
// NVGFramebuffer::bind/render). The original plan mentioned +0x308/+0x320 (right
// only for arm64) and an NVGSurface+0x2b8 for the NVGcontext (nonexistent: the
// context is the first field of the NVGFramebuffer itself).
// ---------------------------------------------------------------------------
#if defined(__arm64__)
constexpr size_t kBlocksOff = 0x308;  // LuaObject::framebuffers.m_values.m_blocks (vector: begin,end,cap)
constexpr size_t kCountOff = 0x320;   // LuaObject::framebuffers.m_values.m_size
#else
constexpr size_t kBlocksOff = 0x338;
constexpr size_t kCountOff = 0x350;
#endif
constexpr size_t kPairStride = 40;   // sizeof(pair<int, NVGFramebuffer>)
constexpr size_t kSegBits = 6;       // 64 elements per block of 4096 bytes (rounded)
constexpr size_t kFbInPair = 8;      // NVGFramebuffer inside the pair
constexpr size_t kGfxCallbackOff = 0x98;  // hdr.gfx.plugdata_draw_callback (see gramsci.hpp)
constexpr int kTriggerLayer = 3;     // empty layer used only to request a repaint

using DrawCb = void (*)(void*, int, t_symbol*, int, t_atom*);
using UpdateImageFn = void (*)(void* nvg, int image, const unsigned char* data);

// ---------------------------------------------------------------------------
// Internal PlugData structures.
// ---------------------------------------------------------------------------
struct Fb0 {
    uintptr_t nvg = 0;
    int image = 0;
    int w = 0, h = 0;
};

// Reads the NVGFramebuffer of layer 0 of a LuaObject. False on any doubt.
inline bool readFb0(uintptr_t luaObject, size_t blocksOff, size_t countOff, Fb0& out) {
    uintptr_t blocksBegin = 0, blocksEnd = 0;
    uint64_t count = 0;
    if (!rdT(luaObject + blocksOff, blocksBegin) || !rdT(luaObject + blocksOff + 8, blocksEnd) ||
        !rdT(luaObject + countOff, count)) return false;
    if (!blocksBegin || blocksEnd < blocksBegin || count == 0 || count > 64) return false;
    const uint64_t nblocks = (blocksEnd - blocksBegin) / 8;
    if (nblocks == 0 || ((count - 1) >> kSegBits) >= nblocks) return false;

    for (uint64_t i = 0; i < count; ++i) {
        uintptr_t block = 0;
        if (!rdT(blocksBegin + (i >> kSegBits) * 8, block)) return false;
        const uintptr_t elem = block + (i & ((1u << kSegBits) - 1)) * kPairStride;
        int layer = 0;
        if (!rdT(elem, layer)) return false;
        if (layer != 0) continue;
        uintptr_t nvg = 0, fb = 0;
        int w = 0, h = 0;
        const uintptr_t f = elem + kFbInPair;
        if (!rdT(f, nvg) || !rdT(f + 8, fb) || !rdT(f + 16, w) || !rdT(f + 20, h)) return false;
        if (!nvg || !fb || w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
        // MNVGframebuffer: ctx at +0 (must match), image id at +8
        uintptr_t fbCtx = 0;
        int image = 0;
        if (!rdT(fb, fbCtx) || fbCtx != nvg || !rdT(fb + 8, image) || image <= 0) return false;
        out.nvg = nvg; out.image = image; out.w = w; out.h = h;
        return true;
    }
    return false;
}

// Walks LuaObject::allDrawTargets (ankerl::unordered_dense::map<t_pdlua*,
// SmallArray<LuaObject*,6>>): m_values is a contiguous std::vector at the start
// of the table. The stride between pairs is not assumed: the key (hdr) is
// searched for and the SmallArray right after it is validated (BeginX, Size, Capacity).
inline int findLuaObjects(uintptr_t table, uintptr_t hdr, uintptr_t* out, int maxOut) {
    uintptr_t vb = 0, ve = 0;
    if (!rdT(table, vb) || !rdT(table + 8, ve) || !vb || ve < vb) return 0;
    const size_t bytes = ve - vb;
    if (bytes == 0 || bytes % 8 != 0 || bytes > (1u << 20)) return 0;
    std::vector<uintptr_t> words(bytes / 8);
    if (!rd(vb, words.data(), bytes)) return 0;
    int n = 0;
    for (size_t i = 0; i < words.size() && n == 0; ++i) {
        if (words[i] != hdr) continue;
        const uintptr_t e = vb + i * 8;
        uintptr_t beginX = 0;
        uint32_t size = 0, cap = 0;
        if (!rdT(e + 8, beginX) || !rdT(e + 16, size) || !rdT(e + 20, cap)) continue;
        if (!beginX || size == 0 || size > 16 || cap < size || cap > 4096) continue;
        for (uint32_t k = 0; k < size && n < maxOut; ++k) {
            uintptr_t lo = 0;
            if (rdT(beginX + k * 8, lo) && lo) out[n++] = lo;
        }
    }
    return n;
}

// ---------------------------------------------------------------------------
// Estado global.
// ---------------------------------------------------------------------------
struct Resolved {
    bool tried = false;
    bool ok = false;
    uintptr_t allDrawTargets = 0;
    UpdateImageFn updateImage = nullptr;
};

struct State {
    // protected by g().mu
    std::vector<uint8_t> pending;
    int pw = 0, ph = 0;
    bool scheduled = false;
    // written on the main thread, read on the Pd thread
    std::atomic<int> texW{0}, texH{0};
    std::atomic<bool> needEnsure{false};
    std::atomic<bool> primed{false};
    // Pd thread only
    DrawCb cb = nullptr;
    std::chrono::steady_clock::time_point lastProbe{}, lastEnsure{};
};

struct Globals {
    std::mutex mu;
    std::unordered_map<void*, State> states;  // stable nodes; entries are never removed
    Resolved res;                             // written once (Pd thread)
    t_symbol* sStart = nullptr;
    t_symbol* sEnd = nullptr;
    int enabled = -1;  // -1 = not read
    int flipY = 0;
};
inline Globals& g() { static Globals x; return x; }

inline bool enabled() {
    Globals& G = g();
    if (G.enabled < 0) {
        const char* v = std::getenv("GRAMSCI_PLUGDATA_GPU");
        G.enabled = (v && v[0] == '0') ? 0 : 1;
        const char* f = std::getenv("GRAMSCI_PLUGDATA_FLIPY");
        G.flipY = (f && f[0] == '1') ? 1 : 0;
    }
    return G.enabled == 1;
}

// Resolves (once) the PlugData symbols from the drawing callback.
inline const Resolved& resolve(DrawCb cb) {
    Globals& G = g();
    if (!G.res.tried) {
        G.res.tried = true;
        static const char* names[2] = {"_nvgUpdateImage", "__ZN9LuaObject14allDrawTargetsE"};
        uintptr_t addr[2];
        findSymbols(reinterpret_cast<const void*>(cb), names, addr, 2);
        if (addr[0] && addr[1]) {
            G.res.updateImage = reinterpret_cast<UpdateImageFn>(addr[0]);
            G.res.allDrawTargets = addr[1];
            G.res.ok = true;
        }
    }
    return G.res;
}

inline DrawCb readCb(void* hdr) {
    uintptr_t v = 0;
    if (!rdT((uintptr_t)hdr + kGfxCallbackOff, v)) return nullptr;
    return reinterpret_cast<DrawCb>(v);
}

inline State& stateFor(void* hdr) {
    Globals& G = g();
    std::lock_guard<std::mutex> lk(G.mu);
    return G.states[hdr];
}

// ---------------------------------------------------------------------------
// Task on the main thread (the one that renders PlugData).
// ---------------------------------------------------------------------------
inline void runOnMain(void* key) {
    Globals& G = g();
    State* st;
    std::vector<uint8_t> data;
    int w, h;
    {
        std::lock_guard<std::mutex> lk(G.mu);
        auto it = G.states.find(key);
        if (it == G.states.end()) return;
        st = &it->second;
        data.swap(st->pending);
        w = st->pw; h = st->ph;
        st->scheduled = false;
    }
    if (!G.res.ok) return;

    uintptr_t targets[8];
    const int nt = findLuaObjects(G.res.allDrawTargets, (uintptr_t)key, targets, 8);
    bool updated = false, haveFb = false;
    for (int i = 0; i < nt; ++i) {
        Fb0 fb;
        if (!readFb0(targets[i], kBlocksOff, kCountOff, fb)) continue;
        haveFb = true;
        st->texW.store(fb.w, std::memory_order_relaxed);
        st->texH.store(fb.h, std::memory_order_relaxed);
        if (data.empty() || fb.w != w || fb.h != h) continue;
        if (G.flipY) {
            std::vector<uint8_t> flipped(data.size());
            const size_t row = (size_t)w * 4;
            for (int y = 0; y < h; ++y)
                std::memcpy(flipped.data() + (size_t)y * row, data.data() + (size_t)(h - 1 - y) * row, row);
            G.res.updateImage(reinterpret_cast<void*>(fb.nvg), fb.image, flipped.data());
        } else {
            G.res.updateImage(reinterpret_cast<void*>(fb.nvg), fb.image, data.data());
        }
        updated = true;
    }
    if (!haveFb) {
        st->texW.store(0, std::memory_order_relaxed);
        st->texH.store(0, std::memory_order_relaxed);
        st->needEnsure.store(true, std::memory_order_release);
    }
    // gives the storage back for reuse
    if (!data.empty()) {
        std::lock_guard<std::mutex> lk(G.mu);
        if (st->pending.capacity() == 0) st->pending.swap(data);
    }
    // asks for a repaint of the object through an empty layer (no primitives); only
    // after the queue of that layer has been created by the Pd thread (ensure).
    if (updated && st->primed.load(std::memory_order_acquire) && st->cb && G.sStart && G.sEnd) {
        st->cb(key, kTriggerLayer, G.sStart, 0, nullptr);
        st->cb(key, kTriggerLayer, G.sEnd, 0, nullptr);
    }
}

inline void schedule(void* key) {
    dispatch_async_f(dispatch_get_main_queue(), key, [](void* k) { runOnMain(k); });
}

}  // namespace pdgpu

// ===========================================================================
// Public API
// ===========================================================================

inline bool plugdataGpuEnabled() { return pdgpu::enabled() && (!isPlugDataLuaHost() || pdimg::available()); }

// Call from the destructor of an object that uses these functions.
inline void plugdataRelease(void* hdr) {
    if (isPlugDataLuaHost()) pdimg::release(hdr);
}

// Paints (empty) layers 0 and 3 so that PlugData creates/resizes the
// framebuffer of layer 0 to the current size (zoom * pixelScale) and the queues
// of the repaint layer. Clears the texture of layer 0: send the frame again.
// Pd thread. Called automatically by plugdataUploadBGRA when needed.
inline bool plugdataEnsureFramebuffer(void* hdr) {
    using namespace pdgpu;
    if (!hdr || !enabled() || isPlugDataLuaHost()) return false;
    Globals& G = g();
    DrawCb cb = readCb(hdr);
    if (!cb) return false;
    if (!G.sStart) { G.sStart = gensym("lua_start_paint"); G.sEnd = gensym("lua_end_paint"); }
    State& st = stateFor(hdr);
    st.cb = cb;
    cb(hdr, 0, G.sStart, 0, nullptr);
    cb(hdr, 0, G.sEnd, 0, nullptr);
    cb(hdr, kTriggerLayer, G.sStart, 0, nullptr);
    cb(hdr, kTriggerLayer, G.sEnd, 0, nullptr);
    st.lastEnsure = std::chrono::steady_clock::now();
    st.primed.store(true, std::memory_order_release);
    return true;
}

// Size (px) of the current texture of layer 0, as of the last probe made on the
// GUI thread. False while unknown (framebuffer not created yet).
inline bool plugdataTextureSize(void* hdr, int* w, int* h) {
    using namespace pdgpu;
    if (!hdr || !enabled()) return false;
    if (isPlugDataLuaHost()) return pdimg::textureSize(hdr, w, h);
    State& st = stateFor(hdr);
    const int tw = st.texW.load(std::memory_order_relaxed), th = st.texH.load(std::memory_order_relaxed);
    if (tw <= 0 || th <= 0) return false;
    if (w) *w = tw;
    if (h) *h = th;
    return true;
}

// Sends a BGRA frame (w*h*4 bytes, contiguous lines, top first) to the texture
// of the object `hdr` (the same pointer passed as target to
// plugdata_draw_callback, that is, the start of t_pdlua/hdr).
//
// Returns true if the frame was accepted (the texture swap happens
// asynchronously on the GUI thread; the last frame replaces a pending one).
// Returns false, with no serious side effect, if: turned off; not PlugData;
// symbols/layout not recognized; the framebuffer does not exist yet (a
// preparation call is made and the caller must try again on the next frame); or
// w,h differ from the texture size (use plugdataTextureSize and render again).
// Pd thread only.
inline bool plugdataUploadBGRA(void* hdr, const uint8_t* bgra, int w, int h) {
    using namespace pdgpu;
    if (!hdr || !bgra || w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
    if (!enabled()) return false;
    if (isPlugDataLuaHost()) return pdimg::upload(hdr, bgra, w, h);
    Globals& G = g();
    DrawCb cb = readCb(hdr);
    if (!cb) return false;  // Pd Vanilla or object without a LuaObject yet
    if (!resolve(cb).ok) return false;
    if (!G.sStart) { G.sStart = gensym("lua_start_paint"); G.sEnd = gensym("lua_end_paint"); }

    State& st = stateFor(hdr);
    st.cb = cb;
    const auto now = std::chrono::steady_clock::now();
    using ms = std::chrono::milliseconds;

    if (st.needEnsure.exchange(false, std::memory_order_acq_rel) || !st.primed.load(std::memory_order_acquire))
        plugdataEnsureFramebuffer(hdr);

    const int tw = st.texW.load(std::memory_order_relaxed), th = st.texH.load(std::memory_order_relaxed);
    const bool known = tw > 0 && th > 0;
    if (known && (tw != w || th != h)) {
        // Texture of another size (zoom/retina changed, or the caller was wrong).
        // Probes every 250 ms and rebuilds the framebuffer at most once a second.
        bool probe = false;
        {
            std::lock_guard<std::mutex> lk(G.mu);
            if (!st.scheduled && now - st.lastProbe > ms(250)) {
                st.lastProbe = now;
                st.scheduled = true;
                probe = true;
            }
        }
        if (now - st.lastEnsure > ms(1000)) plugdataEnsureFramebuffer(hdr);
        if (probe) schedule(hdr);
        return false;
    }

    bool needSchedule = false;
    {
        std::lock_guard<std::mutex> lk(G.mu);
        st.pending.resize((size_t)w * h * 4);
        std::memcpy(st.pending.data(), bgra, st.pending.size());
        st.pw = w; st.ph = h;
        if (!st.scheduled) { st.scheduled = true; needSchedule = true; }
    }
    if (needSchedule) schedule(hdr);
    // While the size is unknown the frame goes along as a probe; it only counts as
    // "true" once the size is known to match.
    return known;
}

}  // namespace gramsci

#endif  // __APPLE__
