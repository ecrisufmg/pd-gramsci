// plugdata_image_win.hpp - direct image in a graphical object of PlugData 0.9.4+ on Windows
//
// Same idea as plugdata_image.hpp (macOS), without PlugData's internal symbols (plugdata.exe has no
// symbol table and `nvgUpdateImage` is `inline`):
//   1. layer 0 of the object gets `lua_draw_image` of a temporary PNG of the image size; with it
//      PlugData creates a texture (NVGImage) kept in the LuaObject;
//   2. a memory scan (safe read) finds that NVGImage by the hash of the path and by the size:
//      { nvg, SmallArray<SubImage>{ptr, size, cap} } with SubImage { id, x, y, w, h };
//   3. on PlugData's message thread (a WH_GETMESSAGE hook on that thread) the frame goes into the
//      resource queue of the asynchronous NanoVG context (`Context::recordingResources`, vector of
//      64-byte ResourceOp, type Update = 3). The offset of the vector is deduced from the known layout
//      of Context: it comes right after `int nextImageId; uint64_t nextFramebufferId; uint32_t nextPathId;`;
//   4. redrawing layer 0 makes PlugData publish the frame and apply the swap on the GL thread.
//
// Everything read from PlugData goes through ReadProcessMemory: an invalid pointer or a different layout
// results in "false" (and the direct upload turns itself off), never in a crash. Diagnostics:
// GRAMSCI_DEBUG_LOG=<file>. GRAMSCI_PLUGDATA_GPU=0 turns it off; GRAMSCI_PLUGDATA_SCALE=<0.25..2> fixes the resolution (default: system scale).
//
// Threads: the public interface is called only from the Pd thread; the scan runs on its own thread;
// apply() runs on PlugData's message thread.

#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gramsci.hpp"

namespace gramsci {
namespace pdimg {

using DrawCb = void (*)(void*, int, t_symbol*, int, t_atom*);

constexpr int kLayer = 0;
constexpr int kMaxW = 3840, kMaxH = 2160;
constexpr size_t kOpSize = 64;           // sizeof(nanovg::Context::ResourceOp)
constexpr size_t kOpData = 40;           // ResourceOp::data (std::vector<unsigned char>)
constexpr unsigned char kOpUpdate = 3;   // ResourceOp::Kind::Update

inline void logLine(const char* fmt, ...) {
    static const char* path = std::getenv("GRAMSCI_DEBUG_LOG");
    if (!path || !*path) return;
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    FILE* fp = std::fopen(path, "a");
    if (!fp) return;
    std::fprintf(fp, "[pdimg %lu] ", GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(fp, fmt, ap);
    va_end(ap);
    std::fputc('\n', fp);
    std::fclose(fp);
}

// ---------------------------------------------------------------------------
// Safe read of the process memory.
// ---------------------------------------------------------------------------
inline bool rd(uintptr_t addr, void* out, size_t n) {
    if (!addr) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, n, &got) && got == n;
}
template <class T>
inline bool rdT(uintptr_t addr, T& v) { return rd(addr, &v, sizeof(T)); }
inline bool plausible(uint64_t p) { return p >= 0x10000 && p < 0x00007FFFFFFF0000ull && (p & 7) == 0; }

// PlugData's hash() (Source/Utility/Hash.h): 32-bit FNV-1a
inline uint32_t pathHash(const char* s) {
    uint32_t h = 0x811c9dc5u;
    for (; *s; ++s) { h ^= static_cast<uint32_t>(static_cast<unsigned char>(*s)); h *= 0x01000193u; }
    return h;
}

// ---------------------------------------------------------------------------
// Running code on PlugData's message thread (the one that records the NanoVG frame).
// ---------------------------------------------------------------------------
namespace gui {
struct Task { void (*fn)(void*); void* arg; };
inline std::mutex& mu() { static std::mutex m; return m; }
inline std::deque<Task>& tasks() { static std::deque<Task> q; return q; }
inline UINT msgId() { static const UINT id = RegisterWindowMessageW(L"gramsci_pdimg_task"); return id; }
inline DWORD& threadId() { static DWORD t = 0; return t; }
inline HHOOK& hook() { static HHOOK h = nullptr; return h; }

inline LRESULT CALLBACK proc(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && reinterpret_cast<MSG*>(lp)->message == msgId()) {
        for (;;) {
            Task t{};
            {
                std::lock_guard<std::mutex> lk(mu());
                if (tasks().empty()) break;
                t = tasks().front();
                tasks().pop_front();
            }
            t.fn(t.arg);
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

inline BOOL CALLBACK enumWindows(HWND h, LPARAM lp) {
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && tid != GetCurrentThreadId() && IsWindowVisible(h)) {
        *reinterpret_cast<DWORD*>(lp) = tid;
        return FALSE;
    }
    return TRUE;
}

inline bool ensure() {
    if (hook()) return true;
    DWORD tid = 0;
    EnumWindows(enumWindows, reinterpret_cast<LPARAM>(&tid));
    if (!tid) return false;                       // there is no window yet
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&proc), &self);
    hook() = SetWindowsHookExW(WH_GETMESSAGE, proc, self, tid);
    threadId() = tid;
    logLine("gui thread %lu hook=%p", tid, static_cast<void*>(hook()));
    return hook() != nullptr;
}

inline bool post(void (*fn)(void*), void* arg) {
    if (!ensure()) return false;
    {
        std::lock_guard<std::mutex> lk(mu());
        tasks().push_back({fn, arg});
    }
    return PostThreadMessageW(threadId(), msgId(), 0, 0) != 0;
}
}  // namespace gui

// ---------------------------------------------------------------------------
// Finding the texture of the object in PlugData memory.
// ---------------------------------------------------------------------------
struct Target {
    uintptr_t image = 0;                 // address of the NVGImage
    uintptr_t nvg = 0;                   // asynchronous context
    int id = 0;                          // virtual id of the image
};

struct SubImage { int id, x, y, w, h; };

inline bool checkImageAt(uintptr_t p, uint32_t key, int w, int h, Target& out) {
    uint32_t k = 0;
    uint64_t q[4] = {};
    if (!rdT(p - 8, k) || k != key || !rd(p, q, sizeof q)) return false;
    if (!plausible(q[0]) || !plausible(q[1]) || static_cast<uint32_t>(q[2]) != 1) return false;   // SmallArray {ptr, u32 size, u32 cap}
    SubImage s{};
    if (!rdT(static_cast<uintptr_t>(q[1]), s)) return false;
    if (s.id < 0x40000000 || s.x != 0 || s.y != 0 || s.w != w || s.h != h) return false;
    out.image = p; out.nvg = static_cast<uintptr_t>(q[0]); out.id = s.id;
    return true;
}

// Scans the private, writable memory of the process for { nvg, {ptr, 1, cap}, ... } whose SubImage has
// the requested size and whose map pair holds the hash of the path before the NVGImage.
// Diagnostics: finds SubImage { virtual id, 0, 0, w, h } anywhere and shows what points to it.
inline void diagnoseImages(int w, int h) {
    std::vector<uintptr_t> subs;
    std::vector<unsigned char> buf(1u << 20);
    uintptr_t addr = 0x10000;
    MEMORY_BASIC_INFORMATION mbi;
    while (addr < 0x00007FFFFFFF0000ull && VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) == sizeof mbi) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), end = base + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (mbi.Protect & PAGE_READWRITE) && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
            for (uintptr_t c = base; c < end; c += buf.size() - 64) {
                const size_t n = std::min<size_t>(buf.size(), end - c);
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(c), buf.data(), n, &got) || got < 40) continue;
                const int32_t* v = reinterpret_cast<const int32_t*>(buf.data());
                for (size_t i = 0; i + 5 <= got / 4; ++i)
                    if (v[i + 3] == w && v[i + 4] == h && v[i + 1] == 0 && v[i + 2] == 0 && (v[i] >> 28) == 4)
                        subs.push_back(c + i * 4);
                if (got < n) break;
            }
        if (end <= addr) break;
        addr = end;
    }
    logLine("diagnose %dx%d: %zu SubImage hits", w, h, subs.size());
    if (subs.empty() || subs.size() > 16) return;
    // who points to them?
    addr = 0x10000;
    int shown = 0;
    while (addr < 0x00007FFFFFFF0000ull && VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) == sizeof mbi) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), end = base + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (mbi.Protect & PAGE_READWRITE) && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
            for (uintptr_t c = base; c < end; c += buf.size() - 64) {
                const size_t n = std::min<size_t>(buf.size(), end - c);
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(c), buf.data(), n, &got) || got < 40) continue;
                const uint64_t* q = reinterpret_cast<const uint64_t*>(buf.data());
                for (size_t i = 0; i < got / 8 && shown < 12; ++i)
                    for (uintptr_t sa : subs)
                        if (q[i] == sa) {
                            ++shown;
                            uint64_t d[8] = {};
                            rd(c + (i >= 2 ? i - 2 : 0) * 8, d, sizeof d);
                            logLine("  ref to %llx at %llx: [-2..+5] = %llx %llx %llx %llx %llx %llx %llx %llx",
                                    static_cast<unsigned long long>(sa), static_cast<unsigned long long>(c + i * 8),
                                    (unsigned long long)d[0], (unsigned long long)d[1], (unsigned long long)d[2], (unsigned long long)d[3],
                                    (unsigned long long)d[4], (unsigned long long)d[5], (unsigned long long)d[6], (unsigned long long)d[7]);
                        }
                if (got < n) break;
            }
        if (end <= addr) break;
        addr = end;
    }
}

inline std::vector<Target> scanImages(uint32_t key, int w, int h) {
    std::vector<Target> out;
    const auto t0 = std::chrono::steady_clock::now();
    size_t scanned = 0, cands = 0;
    std::vector<unsigned char> buf(1u << 20);
    uintptr_t addr = 0x10000;
    MEMORY_BASIC_INFORMATION mbi;
    while (addr < 0x00007FFFFFFF0000ull && VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) == sizeof mbi) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t end = base + mbi.RegionSize;
        const bool ok = mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (mbi.Protect & PAGE_READWRITE) &&
                        !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
        if (ok) {
            for (uintptr_t c = base; c < end; c += buf.size() - 64) {
                const size_t n = std::min<size_t>(buf.size(), end - c);
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(c), buf.data(), n, &got) || got < 40) continue;
                scanned += got;
                const uint64_t* q = reinterpret_cast<const uint64_t*>(buf.data());
                const size_t words = got / 8;
                for (size_t i = 1; i + 4 < words; ++i) {
                    if (static_cast<uint32_t>(q[i + 2]) != 1 || !plausible(q[i]) || !plausible(q[i + 1])) continue;
                    ++cands;
                    Target t;
                    if (checkImageAt(c + i * 8, key, w, h, t)) out.push_back(t);
                }
                if (got < n) break;
            }
        }
        if (end <= addr) break;
        addr = end;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    logLine("scan %dx%d key=%08x: %.0f ms, %.0f MB, %zu candidates, %zu images", w, h, key, ms,
            static_cast<double>(scanned) / 1048576.0, cands, out.size());
    return out;
}

// ---------------------------------------------------------------------------
// Resource queue of the NanoVG context.
// ---------------------------------------------------------------------------
struct Triple { uint64_t b, e, c; };

inline bool validVector(const Triple& v) {
    if (!v.b && !v.e && !v.c) return true;
    return plausible(v.b) && v.b <= v.e && v.e <= v.c && (v.e - v.b) % kOpSize == 0 && (v.c - v.b) % kOpSize == 0 &&
           (v.c - v.b) / kOpSize < 100000;
}

// Offset of Context::recordingResources: it comes right after nextImageId (int), nextFramebufferId (u64)
// and nextPathId (u32); `recordingResources` and `committedResources` are consecutive 24-byte vectors.
inline size_t findQueueOffset(uintptr_t nvg, int imageId) {
    static std::mutex m;
    static std::unordered_map<uintptr_t, size_t> cache;
    {
        std::lock_guard<std::mutex> lk(m);
        auto it = cache.find(nvg);
        if (it != cache.end()) return it->second;
    }
    std::vector<unsigned char> ctx(2048);
    size_t have = 0;
    for (size_t off = 0; off + 256 <= ctx.size(); off += 256)      // how far the memory is readable
        if (rd(nvg + off, ctx.data() + off, 256)) have = off + 256; else break;
    size_t found = 0;
    int nfound = 0;
    for (size_t x = 64; x + 24 + 48 <= have; x += 8) {
        int32_t next;
        uint64_t fb;
        uint32_t path;
        std::memcpy(&next, &ctx[x], 4);
        std::memcpy(&fb, &ctx[x + 8], 8);
        std::memcpy(&path, &ctx[x + 16], 4);
        if (next <= imageId || next >= imageId + 100000 || (next >> 28) != 4) continue;
        if (fb < 1 || fb > 10000000 || path < 1 || path > 100000000) continue;
        Triple v[2];
        std::memcpy(v, &ctx[x + 24], sizeof v);
        if (!validVector(v[0]) || !validVector(v[1])) continue;
        ++nfound;
        if (!found) found = x + 24;
        logLine("queue candidate at +%zu: nextImage=0x%x nextFb=%llu nextPath=%u rec={%llx,%llx,%llx} committed={%llx,%llx,%llx}", x + 24,
                next, static_cast<unsigned long long>(fb), path, static_cast<unsigned long long>(v[0].b),
                static_cast<unsigned long long>(v[0].e), static_cast<unsigned long long>(v[0].c),
                static_cast<unsigned long long>(v[1].b), static_cast<unsigned long long>(v[1].e),
                static_cast<unsigned long long>(v[1].c));
    }
    if (nfound != 1) {
        logLine("queue offset not recognised (%d candidates, %zu bytes read)", nfound, have);
        found = 0;
    }
    std::lock_guard<std::mutex> lk(m);
    cache[nvg] = found;
    return found;
}

// MSVC std::allocator: from 4096 bytes on the block is aligned to 32 and the original pointer is at [p-8];
// deallocation checks it (and ends the process if it does not match). The buffers handed to PlugData follow
// the same scheme; the small ones come straight from the process heap.
constexpr size_t kBigAlloc = 4096;
inline void* stlAlloc(size_t bytes) {
    if (bytes < kBigAlloc) return HeapAlloc(GetProcessHeap(), 0, bytes);
    const uintptr_t c = reinterpret_cast<uintptr_t>(HeapAlloc(GetProcessHeap(), 0, bytes + 39));
    if (!c) return nullptr;
    const uintptr_t p = (c + 39) & ~static_cast<uintptr_t>(31);
    reinterpret_cast<uintptr_t*>(p)[-1] = c;
    return reinterpret_cast<void*>(p);
}
inline void stlFree(void* ptr, size_t bytes) {
    if (!ptr) return;
    if (bytes < kBigAlloc) { HeapFree(GetProcessHeap(), 0, ptr); return; }
    HeapFree(GetProcessHeap(), 0, reinterpret_cast<void*>(reinterpret_cast<uintptr_t*>(ptr)[-1]));
}

// Puts the frame in the resource queue: overwrites a pending update of the same image or appends one.
// Only on PlugData's message thread (the one that writes the queue).
inline bool enqueueUpdate(const Target& t, size_t queueOff, const std::vector<uint8_t>& data) {
    const uintptr_t vec = t.nvg + queueOff;
    Triple v{};
    if (!rdT(vec, v) || !validVector(v)) return false;
    for (uint64_t op = v.e; op >= v.b + kOpSize && v.b; op -= kOpSize) {          // from the last to the first
        const uint64_t o = op - kOpSize;
        unsigned char kind = 0xff;
        int image = 0;
        uint64_t db = 0, de = 0;
        if (!rdT(o, kind) || !rdT(o + 4, image) || !rdT(o + kOpData, db) || !rdT(o + kOpData + 8, de)) return false;
        if (kind == kOpUpdate && image == t.id && db && de - db == data.size()) {
            std::memcpy(reinterpret_cast<void*>(db), data.data(), data.size());
            return true;
        }
    }
    unsigned char* pix = static_cast<unsigned char*>(stlAlloc(data.size()));
    if (!pix) return false;
    std::memcpy(pix, data.data(), data.size());
    unsigned char op[kOpSize] = {};
    op[0] = kOpUpdate;
    std::memcpy(op + 4, &t.id, 4);
    const uint64_t d0 = reinterpret_cast<uint64_t>(pix), d1 = d0 + data.size();
    std::memcpy(op + kOpData, &d0, 8);
    std::memcpy(op + kOpData + 8, &d1, 8);
    std::memcpy(op + kOpData + 16, &d1, 8);
    if (v.e + kOpSize <= v.c) {                                                    // cabe no vetor
        std::memcpy(reinterpret_cast<void*>(v.e), op, kOpSize);
        const uint64_t ne = v.e + kOpSize;
        std::memcpy(reinterpret_cast<void*>(vec + 8), &ne, 8);
        return true;
    }
    const size_t count = static_cast<size_t>((v.e - v.b) / kOpSize);               // cresce o vetor
    const size_t cap = std::max<size_t>(8, count * 2);
    unsigned char* nb = static_cast<unsigned char*>(stlAlloc(cap * kOpSize));
    if (!nb) { stlFree(pix, data.size()); return false; }
    if (count) std::memcpy(nb, reinterpret_cast<void*>(v.b), count * kOpSize);     // bit by bit move (unique_ptr/vector)
    std::memcpy(nb + count * kOpSize, op, kOpSize);
    const uint64_t nbeg = reinterpret_cast<uint64_t>(nb), nend = nbeg + (count + 1) * kOpSize, ncap = nbeg + cap * kOpSize;
    std::memcpy(reinterpret_cast<void*>(vec), &nbeg, 8);
    std::memcpy(reinterpret_cast<void*>(vec + 8), &nend, 8);
    std::memcpy(reinterpret_cast<void*>(vec + 16), &ncap, 8);
    stlFree(reinterpret_cast<void*>(v.b), static_cast<size_t>(v.c - v.b));
    return true;
}

// ---------------------------------------------------------------------------
// State per object.
// ---------------------------------------------------------------------------
struct State {
    std::mutex mu;
    std::vector<uint8_t> pending;        // last frame not delivered yet
    std::string pendingPath;
    int pw = 0, ph = 0;
    bool scheduled = false, busy = false;
    bool scanning = false;
    Target target;                       // texture found (image == 0: not yet)
    std::string targetPath;
    int scanTries = 0;
    std::chrono::steady_clock::time_point lastScan{};
    std::atomic<uint32_t> applied{0};
    std::atomic<bool> ready{false};
    // Pd thread only
    void* hdr = nullptr;
    t_clock* clock = nullptr;
    bool armed = false;
    int tries = 0;
    uint32_t painted = 0;
    int w = 0, h = 0;
    int wantW = 0, wantH = 0;
    std::chrono::steady_clock::time_point wantSince{};
    int shownW = 0, shownH = 0;
    std::string path;
};
using StatePtr = std::shared_ptr<State>;

inline std::mutex& registryMutex() { static std::mutex m; return m; }
inline std::unordered_map<void*, StatePtr>& registry() { static std::unordered_map<void*, StatePtr> r; return r; }
inline std::atomic<bool>& broken() { static std::atomic<bool> b{false}; return b; }

inline bool enabledByEnv() {
    static const bool on = [] { const char* e = std::getenv("GRAMSCI_PLUGDATA_GPU"); return !(e && e[0] == '0'); }();
    return on;
}
inline bool available() { return enabledByEnv() && !broken().load(); }

inline StatePtr find(void* hdr) {
    std::lock_guard<std::mutex> lk(registryMutex());
    auto it = registry().find(hdr);
    return it == registry().end() ? nullptr : it->second;
}

// Looks for the texture on another thread; when found, asks for the pending frame to be delivered.
inline void scheduleApply(const StatePtr& st);

inline void startScan(const StatePtr& st, const std::string& path, int w, int h) {   // st->mu travado
    if (st->scanning) return;
    const auto now = std::chrono::steady_clock::now();
    // progressive backoff: without a texture (object hidden, not drawn yet) the scan cannot run nonstop
    const int backoff = std::min(3000, 150 << std::min(st->scanTries, 5));
    if (st->scanTries > 0 && now - st->lastScan < std::chrono::milliseconds(backoff)) return;
    st->scanning = true;
    st->lastScan = now;
    ++st->scanTries;
    std::thread([st, path, w, h] {
        std::vector<Target> found = scanImages(pathHash(path.c_str()), w, h);
        static std::atomic<int> diag{0};
        if (found.empty() && std::getenv("GRAMSCI_DEBUG_LOG") && diag.fetch_add(1) == 3) diagnoseImages(w, h);       // only once, after a few attempts
        Target best;
        for (const Target& t : found) if (t.id > best.id) best = t;           // the most recent one
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->scanning = false;
            if (best.image) { st->target = best; st->targetPath = path; st->scanTries = 0; }
        }
        if (best.image) {
            logLine("texture found: image=%llx nvg=%llx id=0x%x", static_cast<unsigned long long>(best.image),
                    static_cast<unsigned long long>(best.nvg), best.id);
            std::lock_guard<std::mutex> lk(st->mu);
            scheduleApply(st);
        }
    }).detach();
}

inline bool stillValid(const Target& t, const std::string& path, int w, int h) {
    Target again;
    return checkImageAt(t.image, pathHash(path.c_str()), w, h, again) && again.id == t.id && again.nvg == t.nvg;
}

// PlugData message thread.
inline void apply(const StatePtr& st) {
    std::vector<uint8_t> data;
    std::string path;
    int w, h;
    Target target;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->scheduled = false;
        if (st->pending.empty()) return;
        data.swap(st->pending);
        path = st->pendingPath;
        w = st->pw; h = st->ph;
        st->busy = true;
        target = (st->targetPath == path) ? st->target : Target{};
    }
    bool done = false;
    if (available() && data.size() == static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
        if (target.image && !stillValid(target, path, w, h)) {
            logLine("texture changed: scanning again");
            std::lock_guard<std::mutex> lk(st->mu);
            st->target = Target{};
            target = Target{};
        }
        if (target.image) {
            const size_t off = findQueueOffset(target.nvg, target.id);
            if (!off) {
                broken().store(true);
                logLine("direct image turned off (queue not recognised)");
            } else if (enqueueUpdate(target, off, data)) {
                done = true;
            }
        } else {
            std::lock_guard<std::mutex> lk(st->mu);
            startScan(st, path, w, h);
        }
    }
    std::lock_guard<std::mutex> lk(st->mu);
    st->busy = false;
    if (done) {
        st->ready.store(true);
        st->applied.fetch_add(1);
        if (st->pending.empty()) { data.clear(); st->pending.swap(data); }
    } else if (st->pending.empty()) {
        st->pending.swap(data);
        st->pw = w; st->ph = h; st->pendingPath = path;
    }
}

inline void scheduleApply(const StatePtr& st) {      // st->mu travado
    if (st->scheduled || st->pending.empty()) return;
    st->scheduled = true;
    auto* box = new StatePtr(st);
    const bool ok = gui::post([](void* p) {
        auto* b = static_cast<StatePtr*>(p);
        apply(*b);
        delete b;
    }, box);
    if (!ok) { st->scheduled = false; delete box; }
}

inline void discard(const std::string& path) {
    if (!path.empty()) std::remove(path.c_str());      // the texture itself stays in PlugData until the object is gone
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

inline void tick(State* raw) {
    raw->armed = false;
    const StatePtr st = find(raw->hdr);
    if (!st) return;
    const uint32_t applied = st->applied.load();
    bool pending, scanning;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        pending = !st->pending.empty() || st->busy;
        scanning = st->scanning;
    }
    paint(*st);
    if (pending) {
        std::lock_guard<std::mutex> lk(st->mu);
        scheduleApply(st);
    }
    const bool changed = applied != st->painted;
    st->painted = applied;
    if (scanning) st->tries = std::min(st->tries, 20);        // the scan does not use up the attempts
    if ((pending || changed) && ++st->tries < 150) arm(*st, pending ? 20.0 : 16.0);
    else if (pending && !st->ready.load())
        logLine("object %p: no texture update after %d tries", st->hdr, st->tries);
}

inline double displayScale() {
    static const double s = [] {
        if (const char* v = std::getenv("GRAMSCI_PLUGDATA_SCALE")) return std::clamp(std::atof(v), 0.25, 2.0);
        double r = 1.0;
        using GetDpiForSystemFn = UINT(WINAPI*)();
        if (HMODULE u = GetModuleHandleW(L"user32.dll"))
            if (auto fn = reinterpret_cast<GetDpiForSystemFn>(reinterpret_cast<void*>(GetProcAddress(u, "GetDpiForSystem"))))
                r = static_cast<double>(fn()) / 96.0;
        return std::clamp(r, 1.0, 2.0);
    }();
    return s;
}

struct Placeholder { std::string path; int w, h; };

inline void resizeTexture(State& st, int w, int h) {
    char path[300];
    std::snprintf(path, sizeof path, "%s/gramsci_img_%d_%p_%dx%d.png", tempDir().c_str(), static_cast<int>(_getpid()), st.hdr, w, h);
    {   // opaque black PNG of the requested size, written outside the Pd thread (large: no compression)
        auto* job = new Placeholder{path, w, h};
        std::thread([job] {
            RasterSurface s(job->w, job->h);
            uint8_t* d = s.pixels().data();
            for (size_t i = 0, n = static_cast<size_t>(job->w) * static_cast<size_t>(job->h); i < n; ++i, d += 4) {
                d[0] = 13; d[1] = 16; d[2] = 23; d[3] = 255;
            }
            if (!s.writePNGFile(job->path + ".tmp", job->path)) logLine("could not write %s", job->path.c_str());
            delete job;
        }).detach();
    }
    const std::string old = st.path;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.pending.clear();
        st.target = Target{};
        st.scanTries = 0;
    }
    st.path = path;
    st.w = w; st.h = h;
    st.tries = 0;
    paint(st);
    if (old != st.path) discard(old);
    logLine("object %p: texture %dx%d", st.hdr, w, h);
}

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
