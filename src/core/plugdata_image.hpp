// plugdata_image.hpp - direct image in a graphical object of PlugData 0.9.4 and later (macOS and Linux)
//
// Included by plugdata_gpu.hpp, which holds the public interface.
//
// In 0.9.4 the object records a list of commands; the drawing happens in an asynchronous NanoVG layer (the
// interface thread records the frame, another thread replays it). To show pixels:
//   1. layer 0 of the object gets `lua_draw_image` of a temporary PNG of the image size; with it PlugData
//      creates a texture (NVGImage) kept in the object;
//   2. on the interface thread, the texture is found in NVGImage::allImages (the key stored before each
//      image is the hash of the path) and updated with nanovg::nvgUpdateImage, the same function PlugData
//      uses. That function only queues the update, which goes along with the next recorded frame;
//   3. redrawing layer 0 asks for that frame.
//
// So that the queue does not grow when no frame is recorded (hidden window), an update still in the queue
// is overwritten instead of appending another. The queue is located in memory on the first update; if it is
// not recognized, the upload is turned off.
//
// What depends on the system is in `pdimg::sys`: on macOS, right here (symbols in the Mach-O image,
// vm_read_overwrite, main queue); on Linux, in plugdata_image_sys_linux.hpp. Diagnostics in
// /tmp/gramsci_image.log. GRAMSCI_PLUGDATA_GPU=0 turns it off; GRAMSCI_PLUGDATA_SCALE=<0.25..2> fixes the
// resolution (default: that of the main screen on macOS; GDK_SCALE or 1 on Linux).
//
// Threads: the public interface is called only from the Pd thread; apply() and discard() run on the
// interface thread.

#pragma once

#ifdef __APPLE__
#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "gramsci.hpp"
#ifdef __linux__
#include "plugdata_image_sys_linux.hpp"
#endif

#ifdef __APPLE__
namespace gramsci {
namespace pdimg {
namespace sys {

using macho::rd;
using macho::rdT;

// `names` in the ELF form; in Mach-O the symbols have one more underscore
inline bool symbolNames(const char* const* names, uintptr_t* out, size_t n) {
    std::vector<std::string> full;
    std::vector<const char*> ptrs;
    for (size_t i = 0; i < n; ++i) full.push_back(std::string("_") + names[i]);
    for (const std::string& f : full) ptrs.push_back(f.c_str());
    macho::findSymbols(plugDataLuaTestSymbol(), ptrs.data(), out, n);
    return true;
}

inline bool postGui(void (*fn)(void*), void* arg) {
    dispatch_async_f(dispatch_get_main_queue(), arg, fn);
    return true;
}

inline void runInBackground(void (*fn)(void*), void* arg) {
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), arg, fn);
}

inline double displayScale() {
    double r = 2.0;
    if (CGDisplayModeRef m = CGDisplayCopyDisplayMode(CGMainDisplayID())) {
        const size_t px = CGDisplayModeGetPixelWidth(m), pt = CGDisplayModeGetWidth(m);
        if (px && pt) r = static_cast<double>(px) / static_cast<double>(pt);
        CGDisplayModeRelease(m);
    }
    return std::clamp(r, 1.0, 2.0);
}

}  // namespace sys
}  // namespace pdimg
}  // namespace gramsci
#endif  // __APPLE__

namespace gramsci {
namespace pdimg {

using DrawCb = void (*)(void*, int, t_symbol*, int, t_atom*);
using UpdateImageFn = void (*)(void* nvg, int image, const unsigned char* data);
using DeleteImageFn = void (*)(void* nvgImage);

constexpr int kLayer = 0;
constexpr int kMaxW = 3840, kMaxH = 2160;   // maximum of webview_host (PlugData splits above 8192)
constexpr size_t kOpSize = 64;           // sizeof(nanovg::Context::ResourceOp)
constexpr size_t kOpData = 40;           // ResourceOp::data (std::vector<unsigned char>)
constexpr unsigned char kOpUpdate = 3;   // ResourceOp::Kind::Update

inline void logLine(const char* fmt, ...) {
    static std::mutex m;
    static int lines = 0;
    std::lock_guard<std::mutex> lk(m);
    if (lines >= 200) return;
    FILE* fp = std::fopen("/tmp/gramsci_image.log", "a");
    if (!fp) return;
    ++lines;
    std::fprintf(fp, "[%d] ", static_cast<int>(getpid()));
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(fp, fmt, ap);
    va_end(ap);
    std::fputc('\n', fp);
    std::fclose(fp);
}

// ---------------------------------------------------------------------------
// PlugData functions and data.
// ---------------------------------------------------------------------------
struct Symbols {
    uintptr_t allImages = 0;             // ankerl set: the std::vector<NVGImage*> comes first
    UpdateImageFn updateImage = nullptr;
    DeleteImageFn deleteImage = nullptr;
    bool ok = false;
};

inline const Symbols& symbols() {
    static const Symbols s = [] {
        Symbols r;
        static const char* names[3] = {"_ZN8NVGImage9allImagesE",
                                       "_ZN6nanovg14nvgUpdateImageEP10NVGcontextiPKh",
                                       "_ZN8NVGImage11deleteImageEv"};
        uintptr_t a[3] = {};
        const bool found = sys::symbolNames(names, a, 3);
        r.allImages = a[0];
        r.updateImage = reinterpret_cast<UpdateImageFn>(a[1]);
        r.deleteImage = reinterpret_cast<DeleteImageFn>(a[2]);
        r.ok = found && a[0] && a[1];
        logLine("symbols: allImages=%d updateImage=%d deleteImage=%d", a[0] != 0, a[1] != 0, a[2] != 0);
        return r;
    }();
    return s;
}

// PlugData's hash() (Source/Utility/Hash.h): 32-bit FNV-1a
inline uint32_t pathHash(const char* s) {
    uint32_t h = 0x811c9dc5u;
    for (; *s; ++s) { h ^= static_cast<uint32_t>(*s); h *= 0x01000193u; }
    return h;
}

// ---------------------------------------------------------------------------
// State per object.
// ---------------------------------------------------------------------------
struct State {
    // protected by mu
    std::mutex mu;
    std::vector<uint8_t> pending;        // last frame not delivered yet
    std::string pendingPath;
    int pw = 0, ph = 0;
    bool scheduled = false, busy = false;
    // interface thread -> Pd thread
    std::atomic<uint32_t> applied{0};
    std::atomic<bool> ready{false};      // some texture of the object has already received a frame
    // Pd thread only
    void* hdr = nullptr;
    t_clock* clock = nullptr;
    bool armed = false;
    int tries = 0;
    uint32_t painted = 0;
    int w = 0, h = 0;                    // current size of the texture
    int wantW = 0, wantH = 0;
    std::chrono::steady_clock::time_point wantSince{};
    int shownW = 0, shownH = 0;          // size of the object in the last drawing of layer 0
    std::string path;
};
using StatePtr = std::shared_ptr<State>;

inline std::mutex& registryMutex() { static std::mutex m; return m; }
inline std::unordered_map<void*, StatePtr>& registry() { static std::unordered_map<void*, StatePtr> r; return r; }
inline std::atomic<bool>& broken() { static std::atomic<bool> b{false}; return b; }

inline bool available() { return !broken().load() && symbols().ok; }

inline StatePtr find(void* hdr) {
    std::lock_guard<std::mutex> lk(registryMutex());
    auto it = registry().find(hdr);
    return it == registry().end() ? nullptr : it->second;
}

// ---------------------------------------------------------------------------
// Interface thread.
// ---------------------------------------------------------------------------
struct Target {
    uintptr_t image = 0;                 // NVGImage*
    uintptr_t nvg = 0;                   // asynchronous context
    int id = 0;
};

// Textures created by PlugData for `path`; with w > 0, only those of that size.
inline std::vector<Target> findImages(const std::string& path, int w, int h) {
    std::vector<Target> out;
    uintptr_t begin = 0, end = 0;
    const uintptr_t set = symbols().allImages;
    if (!sys::rdT(set, begin) || !sys::rdT(set + 8, end) || !begin || end < begin) return out;
    const size_t bytes = end - begin;
    if (bytes == 0 || bytes % 8 != 0 || bytes > (1u << 22)) return out;
    std::vector<uintptr_t> images(bytes / 8);
    if (!sys::rd(begin, images.data(), bytes)) return out;
    const uint32_t key = pathHash(path.c_str());
    for (uintptr_t p : images) {
        uint32_t k = 0, size = 0;
        uintptr_t nvg = 0, sub = 0;
        // map pair: { uint32 key; (alignment); NVGImage { nvg; SmallArray<SubImage> {ptr, size, cap} } }
        if (!sys::rdT(p - 8, k) || k != key) continue;
        if (!sys::rdT(p, nvg) || !sys::rdT(p + 8, sub) || !sys::rdT(p + 16, size) || !nvg || !sub || size != 1) continue;
        struct { int id, x, y, w, h; } s{};
        if (!sys::rdT(sub, s) || s.id <= 0 || s.x != 0 || s.y != 0) continue;
        if (w > 0 && (s.w != w || s.h != h)) continue;
        out.push_back({p, nvg, s.id});
    }
    return out;
}

// Looks for the update of image `id` in the queue `std::vector<ResourceOp>` at ctx+off; returns its pixels.
inline unsigned char* queuedUpdate(uintptr_t ctx, size_t off, int id, size_t bytes, bool lastOnly) {
    uintptr_t b = 0, e = 0, c = 0;
    if (!sys::rdT(ctx + off, b) || !sys::rdT(ctx + off + 8, e) || !sys::rdT(ctx + off + 16, c)) return nullptr;
    if (!b || e <= b || c < e || (e - b) % kOpSize != 0 || (e - b) / kOpSize > 100000) return nullptr;
    for (uintptr_t op = e - kOpSize;; op -= kOpSize) {
        unsigned char kind = 0xff;
        int image = 0;
        uintptr_t db = 0, de = 0;
        if (!sys::rdT(op, kind) || !sys::rdT(op + 4, image)) return nullptr;
        if (kind == kOpUpdate && image == id && sys::rdT(op + kOpData, db) && sys::rdT(op + kOpData + 8, de) &&
            db && de - db == bytes)
            return reinterpret_cast<unsigned char*>(db);
        if (lastOnly || op == b) return nullptr;
    }
}

inline bool updateTexture(const Target& t, const std::vector<uint8_t>& data) {
    static size_t queueOffset = 0;       // position of Context::recordingResources (interface thread only)
    if (queueOffset) {
        if (unsigned char* old = queuedUpdate(t.nvg, queueOffset, t.id, data.size(), false)) {
            std::memcpy(old, data.data(), data.size());
            return true;
        }
    }
    symbols().updateImage(reinterpret_cast<void*>(t.nvg), t.id, data.data());
    if (!queueOffset) {
        for (size_t off = 8; off < 1024 && !queueOffset; off += 8)
            if (queuedUpdate(t.nvg, off, t.id, data.size(), true)) queueOffset = off;
        if (!queueOffset) {
            broken().store(true);
            logLine("update queue not recognised: direct image turned off");
            return false;
        }
        logLine("update queue found at offset %zu; image %d (%zu bytes)", queueOffset, t.id, data.size());
    }
    return true;
}

inline void apply(const StatePtr& st) {
    std::vector<uint8_t> data;
    std::string path;
    int w, h;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->scheduled = false;
        if (st->pending.empty()) return;
        data.swap(st->pending);
        path = st->pendingPath;
        w = st->pw; h = st->ph;
        st->busy = true;
    }
    bool done = false;
    if (available() && data.size() == static_cast<size_t>(w) * static_cast<size_t>(h) * 4u)
        for (const Target& t : findImages(path, w, h)) {
            if (!updateTexture(t, data)) break;
            done = true;
        }
    std::lock_guard<std::mutex> lk(st->mu);
    st->busy = false;
    if (done) {
        st->ready.store(true);
        st->applied.fetch_add(1);
        if (st->pending.empty()) {       // gives the storage back (the Pd thread does not need to allocate again)
            data.clear();
            st->pending.swap(data);
        }
    } else if (st->pending.empty()) {    // texture not created yet: tries again after the drawing
        st->pending.swap(data);
        st->pw = w; st->ph = h; st->pendingPath = path;
    }
}

inline void scheduleApply(const StatePtr& st) {      // st->mu travado
    if (st->scheduled || st->pending.empty()) return;
    st->scheduled = true;
    auto* box = new StatePtr(st);
    const bool ok = sys::postGui([](void* p) {
        auto* b = static_cast<StatePtr*>(p);
        apply(*b);
        delete b;
    }, box);
    if (!ok) { st->scheduled = false; delete box; }
}

// Releases the texture and the file of a size no longer used.
inline void discard(const std::string& path) {
    if (path.empty()) return;
    auto* box = new std::string(path);
    const bool ok = sys::postGui([](void* p) {
        auto* s = static_cast<std::string*>(p);
        if (available() && symbols().deleteImage)
            for (const Target& t : findImages(*s, 0, 0)) symbols().deleteImage(reinterpret_cast<void*>(t.image));
        std::remove(s->c_str());
        delete s;
    }, box);
    if (!ok) { std::remove(box->c_str()); delete box; }
}

// ---------------------------------------------------------------------------
// Pd thread.
// ---------------------------------------------------------------------------
inline const PdLuaCompatibleHeader* header(const void* hdr) { return static_cast<const PdLuaCompatibleHeader*>(hdr); }

inline void paint(State& st) {
    const auto* h = header(st.hdr);
    const DrawCb cb = h->gfx.plugdata_draw_callback;
    if (!cb || st.path.empty()) return;
    st.shownW = h->gfx.width; st.shownH = h->gfx.height;
    t_atom a[3];
    cb(st.hdr, kLayer, gensym("lua_start_paint"), 0, nullptr);
    SETFLOAT(&a[0], static_cast<t_float>(st.shownW) / static_cast<t_float>(st.w));
    SETFLOAT(&a[1], static_cast<t_float>(st.shownH) / static_cast<t_float>(st.h));
    cb(st.hdr, kLayer, gensym("lua_scale"), 2, a);
    SETSYMBOL(&a[0], gensym(st.path.c_str()));
    SETFLOAT(&a[1], 0.0f);
    SETFLOAT(&a[2], 0.0f);
    cb(st.hdr, kLayer, gensym("lua_draw_image"), 3, a);
    cb(st.hdr, kLayer, gensym("lua_end_paint"), 0, nullptr);
}

inline void arm(State& st, double ms) {
    if (st.armed) return;
    st.armed = true;
    clock_delay(st.clock, ms);
}

// Redraws until the last texture update has been followed by a drawing.
inline void tick(State* raw) {
    raw->armed = false;
    const StatePtr st = find(raw->hdr);
    if (!st) return;
    const uint32_t applied = st->applied.load();
    bool pending;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        pending = !st->pending.empty() || st->busy;
    }
    paint(*st);
    if (pending) {
        std::lock_guard<std::mutex> lk(st->mu);
        scheduleApply(st);
    }
    const bool changed = applied != st->painted;
    st->painted = applied;
    if ((pending || changed) && ++st->tries < 150) arm(*st, pending ? 20.0 : 16.0);
    else if (pending && !st->ready.load())
        logLine("object %p: plugdata did not create a %dx%d texture (is the object visible?)", st->hdr, st->w, st->h);
}

inline double displayScale() {
    static const double s = [] {
        if (const char* v = std::getenv("GRAMSCI_PLUGDATA_SCALE")) return std::clamp(std::atof(v), 0.25, 2.0);
        return sys::displayScale();
    }();
    return s;
}

// Opaque black PNG of the requested size. Large (no compression): written outside the Pd thread.
struct Placeholder { std::string path; int w, h; };
inline void writePlaceholder(void* p) {
    auto* job = static_cast<Placeholder*>(p);
    RasterSurface s(job->w, job->h);
    uint8_t* d = s.pixels().data();
    for (size_t i = 0, n = static_cast<size_t>(job->w) * static_cast<size_t>(job->h); i < n; ++i, d += 4) {
        d[0] = 13; d[1] = 16; d[2] = 23; d[3] = 255;
    }
    if (!s.writePNGFile(job->path + ".tmp", job->path)) logLine("could not write %s", job->path.c_str());
    delete job;
}

// Changes the texture size: new PNG and disposal of the previous one. While the file does not exist PlugData
// draws nothing; the following redraws load it.
inline void resizeTexture(State& st, int w, int h) {
    char path[256];
    std::snprintf(path, sizeof path, "/tmp/gramsci_img_%d_%p_%dx%d.png", static_cast<int>(getpid()), st.hdr, w, h);
    sys::runInBackground(&writePlaceholder, new Placeholder{path, w, h});
    const std::string old = st.path;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.pending.clear();
    }
    st.path = path;
    st.w = w; st.h = h;
    st.tries = 0;
    paint(st);
    if (old != st.path) discard(old);
    logLine("object %p: texture %dx%d", st.hdr, w, h);
}

// State of the object, with the texture at the current size. Null while there is no graphical component.
inline StatePtr prepare(void* hdr) {
    if (!hdr || !available()) return nullptr;
    const auto* h = header(hdr);
    if (!h->gfx.plugdata_draw_callback || h->gfx.width <= 0 || h->gfx.height <= 0) return nullptr;
    StatePtr st = find(hdr);
    if (!st) {
        st = std::make_shared<State>();
        st->hdr = hdr;
        st->clock = clock_new(st.get(), reinterpret_cast<t_method>(&tick));
        std::lock_guard<std::mutex> lk(registryMutex());
        registry()[hdr] = st;
    }
    const double scale = std::min({displayScale(), static_cast<double>(kMaxW) / h->gfx.width,
                                   static_cast<double>(kMaxH) / h->gfx.height});
    const int ww = std::max(1, static_cast<int>(std::lround(h->gfx.width * scale)));
    const int wh = std::max(1, static_cast<int>(std::lround(h->gfx.height * scale)));
    const auto now = std::chrono::steady_clock::now();
    if (ww != st->wantW || wh != st->wantH) { st->wantW = ww; st->wantH = wh; st->wantSince = now; }
    // while resizing, the old texture is stretched until the size settles
    if ((ww != st->w || wh != st->h) && (st->w == 0 || now - st->wantSince > std::chrono::milliseconds(300))) {
        resizeTexture(*st, ww, wh);
        arm(*st, 20.0);
    } else if (h->gfx.width != st->shownW || h->gfx.height != st->shownH) {
        st->tries = 0;
        arm(*st, 1.0);
    }
    return st;
}

inline bool textureSize(void* hdr, int* w, int* h) {
    const StatePtr st = prepare(hdr);
    if (!st) return false;
    if (w) *w = st->w;
    if (h) *h = st->h;
    return true;
}

// Accepts a BGRA frame of the texture size. True once the texture is receiving frames.
inline bool upload(void* hdr, const uint8_t* bgra, int w, int h) {
    const StatePtr st = prepare(hdr);
    if (!st || !bgra || w != st->w || h != st->h) return false;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->pending.assign(bgra, bgra + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        st->pendingPath = st->path;
        st->pw = w; st->ph = h;
        scheduleApply(st);
    }
    st->tries = 0;
    arm(*st, 8.0);
    return st->ready.load();
}

// Call from the destructor of the object.
inline void release(void* hdr) {
    StatePtr st;
    {
        std::lock_guard<std::mutex> lk(registryMutex());
        auto it = registry().find(hdr);
        if (it == registry().end()) return;
        st = it->second;
        registry().erase(it);
    }
    clock_free(st->clock);
    st->clock = nullptr;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->pending.clear();
    }
    discard(st->path);
}

}  // namespace pdimg
}  // namespace gramsci
