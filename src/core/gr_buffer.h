/**
 * @file gr_buffer.h
 * @brief Named audio buffers shared by gr.buf~, gr.play~, gr.rec~ (and any reader, e.g. gr.bufgrain~).
 *
 * The samples always live in Pd arrays (one array per channel), so any external that reads Pd arrays
 * (tabread4~, tabwrite~, array get ...) sees the same data. This header adds the *naming* on top:
 *
 *   - a registry bound to the Pd symbol `#gr.buffers`, shared by every external binary (each one is its
 *     own shared library, so no C++ static is shared: the registry is found through Pd's symbol table);
 *   - `Node`: what a gr.buf~ publishes (array names, channel count, activity of readers and writer);
 *   - `resolve()`: name -> channel arrays (a gr.buf~ first, then plain Pd arrays);
 *   - `Link`: what a reader/writer object holds. It resolves on the Pd thread and publishes an immutable
 *     `Binding` snapshot that the audio thread reads with one atomic load.
 *
 * Threads
 *   - Pd thread: resolve(), Link::rebind(), Node::publish(), reader/writer slot claims.
 *   - Audio thread: Link::get(), Node::setReader(), Node::advanceWrite() (relaxed atomics only; never
 *     locks, allocates or looks up symbols).
 *   - The array memory is the one of Pd: a resize or delete is announced by Pd itself through
 *     garray_usedindsp() (the DSP chain is rebuilt), exactly as for tabread~. Link::rebind() also runs
 *     after every Node layout change and at a slow poll rate, to catch arrays that appear later.
 *
 * Name binding (Link::name, `@buf name`), first match wins; "Z" is the $0 of the asking patch:
 *   1. gr.buf~ registered as "Z-name" (a gr.buf~ with prefix `name` in the same patch);
 *   2. gr.buf~ registered as "name"  (a gr.buf~ with @global 1, or a name typed with its own $0-);
 *   3. Pd arrays "Z-name-0", "Z-name-1", ... (consecutive) or the mono array "Z-name";
 *   4. Pd arrays "name-0", "name-1", ... or the mono array "name".
 *
 * Protocol version: 1
 */
#ifndef GR_BUFFER_H
#define GR_BUFFER_H

#include "m_pd.h"
#include "g_canvas.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace gramsci {
namespace buffer {

constexpr int kMaxChannels = 128;
constexpr int kMaxReaders = 16;

enum ReaderState : uint8_t { ReaderIdle = 0, ReaderPlaying = 1, ReaderPaused = 2 };

// What one gr.buf~ publishes. Created and freed by the gr.buf~; other objects hold it by shared_ptr.
struct Node {
    std::string key;                        // registered name ("1234-buf" or the global name)
    std::atomic<bool> alive{true};
    std::atomic<uint32_t> gen{1};           // changes whenever the arrays or the size change

    // layout (Pd thread writes, anyone reads under `m`)
    mutable std::mutex m;
    std::vector<t_symbol*> arrays;          // the actual Pd array name of every channel
    std::atomic<int> frames{0};
    std::atomic<float> sr{0.0f};

    // activity, lock free
    std::atomic<const void*> writer{nullptr};     // object recording into the buffer (one at a time)
    std::atomic<uint32_t> write_pos{0};           // frame after the last one written
    std::atomic<uint64_t> write_count{0};         // frames written so far (monotonic)
    std::atomic<bool> write_wrapped{false};
    struct Reader {
        std::atomic<const void*> owner{nullptr};
        std::atomic<float> pos{0.0f};             // 0..1 of the buffer
        std::atomic<uint8_t> state{ReaderIdle};
    } readers[kMaxReaders];

    std::vector<t_symbol*> layout() const {
        std::lock_guard<std::mutex> lk(m);
        return arrays;
    }

    // Pd thread. Returns true when something changed (and bumps `gen`)
    bool publish(const std::vector<t_symbol*>& names, int nframes, float rate) {
        bool changed;
        {
            std::lock_guard<std::mutex> lk(m);
            changed = names != arrays;
            arrays = names;
        }
        if (frames.exchange(nframes) != nframes) changed = true;
        sr.store(rate);
        if (changed) gen.fetch_add(1, std::memory_order_acq_rel);
        return changed;
    }

    int claimReader(const void* who) {
        for (int i = 0; i < kMaxReaders; ++i) {
            const void* none = nullptr;
            if (readers[i].owner.compare_exchange_strong(none, who)) return i;
        }
        return -1;
    }
    void releaseReader(int slot, const void* who) {
        if (slot < 0 || slot >= kMaxReaders) return;
        const void* me = who;
        if (readers[slot].owner.compare_exchange_strong(me, nullptr)) {
            readers[slot].state.store(ReaderIdle);
            readers[slot].pos.store(0.0f);
        }
    }
    void setReader(int slot, float pos, uint8_t state) {      // audio thread
        if (slot < 0 || slot >= kMaxReaders) return;
        readers[slot].pos.store(pos, std::memory_order_relaxed);
        readers[slot].state.store(state, std::memory_order_relaxed);
    }
    int activeReaders() const {
        int n = 0;
        for (const auto& r : readers)
            if (r.owner.load(std::memory_order_relaxed) && r.state.load(std::memory_order_relaxed) != ReaderIdle) ++n;
        return n;
    }

    // One writer at a time. true when `who` now owns (or already owned) the write head
    bool claimWriter(const void* who) {
        const void* none = nullptr;
        return writer.compare_exchange_strong(none, who) || none == who;
    }
    void releaseWriter(const void* who) {
        const void* me = who;
        writer.compare_exchange_strong(me, nullptr);
    }
    // audio thread: `n` frames written, the head is now at `pos`
    void advanceWrite(uint32_t pos, uint32_t n, bool wrapped) {
        write_pos.store(pos, std::memory_order_release);
        if (wrapped) write_wrapped.store(true, std::memory_order_relaxed);
        write_count.fetch_add(n, std::memory_order_acq_rel);
    }
};

// ---------------------------------------------------------------------------------------- registry
struct RegistryImpl {
    std::mutex m;
    std::unordered_map<std::string, std::shared_ptr<Node>> map;
};
struct Registry {
    t_pd pd;
    RegistryImpl* impl;
};

inline Registry* registry() {
    t_symbol* s = gensym("#gr.buffers");
    if (s->s_thing && !std::strcmp(class_getname(*s->s_thing), "gr.buffers"))
        return reinterpret_cast<Registry*>(s->s_thing);
    static t_class* cls = class_new(gensym("gr.buffers"), nullptr, nullptr, sizeof(Registry), CLASS_PD, A_NULL);
    auto* r = reinterpret_cast<Registry*>(pd_new(cls));
    r->impl = new RegistryImpl();
    pd_bind(&r->pd, s);
    return r;
}

// A gr.buf~ announces itself under `key`. A second one with the same key replaces the first in the table
inline std::shared_ptr<Node> publishNode(const std::string& key) {
    RegistryImpl* r = registry()->impl;
    auto node = std::make_shared<Node>();
    node->key = key;
    std::lock_guard<std::mutex> lk(r->m);
    r->map[key] = node;
    return node;
}

inline void releaseNode(const std::shared_ptr<Node>& node) {
    if (!node) return;
    node->alive.store(false);
    node->gen.fetch_add(1);
    RegistryImpl* r = registry()->impl;
    std::lock_guard<std::mutex> lk(r->m);
    auto it = r->map.find(node->key);
    if (it != r->map.end() && it->second == node) r->map.erase(it);
}

inline std::shared_ptr<Node> findNode(const std::string& key) {
    RegistryImpl* r = registry()->impl;
    std::lock_guard<std::mutex> lk(r->m);
    auto it = r->map.find(key);
    return it == r->map.end() ? nullptr : it->second;
}

// Names of all registered gr.buf~ (for listings)
inline std::vector<std::string> nodeNames() {
    RegistryImpl* r = registry()->impl;
    std::lock_guard<std::mutex> lk(r->m);
    std::vector<std::string> out;
    for (auto& kv : r->map) out.push_back(kv.first);
    std::sort(out.begin(), out.end());
    return out;
}

// ---------------------------------------------------------------------------------------- binding
inline t_garray* findArray(t_symbol* s) {
    if (!s || !s->s_name || !s->s_name[0]) return nullptr;
    return reinterpret_cast<t_garray*>(pd_findbyclass(s, garray_class));
}

// Samples of one channel, as Pd has them now (v == nullptr: no array)
struct Chan {
    t_word* v = nullptr;
    int n = 0;
};
inline Chan chanOf(t_garray* ga) {
    Chan c;
    int n = 0;
    t_word* v = nullptr;
    if (ga && garray_getfloatwords(ga, &n, &v) && v && n > 0) { c.v = v; c.n = n; }
    return c;
}

// Immutable result of a resolution
struct Binding {
    std::string name;                        // what the user asked for
    std::string key;                         // what it resolved to ("" when nothing was found)
    bool fromNode = false;                   // true: a gr.buf~; false: plain Pd arrays
    std::shared_ptr<Node> node;              // only for a gr.buf~
    std::vector<t_symbol*> names;            // array names, one per channel
    std::vector<t_garray*> ga;               // the arrays (nullptr: missing)
    float array_sr = 0.0f;                   // explicit sample rate for plain Pd arrays (0 = host sr)
    int channels() const { return static_cast<int>(ga.size()); }
    float sourceSr(float fallback_sr = 0.0f) const {
        if (node) {
            const float s = node->sr.load(std::memory_order_relaxed);
            if (s > 0.0f) return s;
        }
        return (array_sr > 0.0f) ? array_sr : fallback_sr;
    }
    double srRatio(float host_sr, bool sr_comp) const {
        if (!sr_comp || !(host_sr > 0.0f)) return 1.0;
        const float src = sourceSr(0.0f);
        if (!(src > 0.0f)) return 1.0;
        return static_cast<double>(src) / static_cast<double>(host_sr);
    }
    bool ok() const {
        for (auto* g : ga) if (g) return true;
        return false;
    }
    // shortest channel (0 when there is none): the length every channel can be read to
    int frames() const {
        int n = -1;
        for (auto* g : ga) {
            const Chan c = chanOf(g);
            if (!c.v) continue;
            n = n < 0 ? c.n : std::min(n, c.n);
        }
        return std::max(0, n);
    }
};

inline Binding resolve(const std::string& name, const std::string& zero) {
    Binding b;
    b.name = name;
    if (name.empty()) return b;
    std::vector<std::string> keys;
    if (!zero.empty() && name.rfind(zero + "-", 0) != 0) keys.push_back(zero + "-" + name);
    keys.push_back(name);
    for (const std::string& key : keys) {
        if (auto node = findNode(key)) {
            std::vector<t_symbol*> names = node->layout();
            Binding nb;
            nb.name = name;
            nb.key = key;
            nb.fromNode = true;
            nb.node = node;
            nb.names = names;
            for (auto* s : names) nb.ga.push_back(findArray(s));
            if (nb.ok()) return nb;
        }
    }
    for (const std::string& key : keys) {
        Binding ab;
        ab.name = name;
        ab.key = key;
        if (findArray(gensym((key + "-0").c_str()))) {
            for (int c = 0; c < kMaxChannels; ++c) {
                t_symbol* s = gensym((key + "-" + std::to_string(c)).c_str());
                t_garray* ga = findArray(s);
                if (!ga) break;
                ab.names.push_back(s);
                ab.ga.push_back(ga);
            }
            return ab;
        }
        if (t_garray* ga = findArray(gensym(key.c_str()))) {
            ab.names.push_back(gensym(key.c_str()));
            ab.ga.push_back(ga);
            return ab;
        }
    }
    return b;
}

// What a reader or writer object holds. Pd thread: setName/rebind/poll/release. Audio thread: get().
class Link {
public:
    std::string name;
    std::string zero;                         // $0 of the patch that holds the object
    float array_sr = 0.0f;                    // explicit SR for plain Pd arrays (0 = host SR)

    ~Link() { release(); }

    std::shared_ptr<const Binding> get() const { return std::atomic_load(&snap_); }
    int slot() const { return slot_.load(std::memory_order_relaxed); }
    std::shared_ptr<Node> node() const {
        auto b = get();
        return b ? b->node : nullptr;
    }

    // Resolves again. Returns true when the binding is not the same as before
    bool rebind(const void* who) {
        auto next = std::make_shared<Binding>(resolve(name, zero));
        next->array_sr = array_sr;
        auto prev = get();
        const bool same = prev && prev->node == next->node && prev->ga == next->ga &&
                          prev->names == next->names && prev->array_sr == next->array_sr;
        if (same) { seen_gen_ = next->node ? next->node->gen.load() : 0; return false; }
        if (prev && prev->node && prev->node != next->node) {
            prev->node->releaseReader(slot(), who);
            slot_.store(-1);
        }
        if (next->node && slot() < 0) slot_.store(next->node->claimReader(who));
        for (auto* ga : next->ga) if (ga) garray_usedindsp(ga);
        seen_gen_ = next->node ? next->node->gen.load() : 0;
        std::atomic_store(&snap_, std::shared_ptr<const Binding>(next));
        return true;
    }

    // Slow poll (Pd thread): true when it had to rebind to something different
    bool poll(const void* who) {
        auto cur = get();
        const uint32_t g = (cur && cur->node) ? cur->node->gen.load() : 0;
        const bool lost = cur && cur->node && !cur->node->alive.load();
        if (cur && cur->ok() && !lost && g == seen_gen_ && !arraysMoved(*cur)) return false;
        return rebind(who);
    }

    void release(const void* who = nullptr) {
        auto cur = get();
        if (cur && cur->node && who) cur->node->releaseReader(slot(), who);
        slot_.store(-1);
        std::atomic_store(&snap_, std::shared_ptr<const Binding>());
    }

private:
    static bool arraysMoved(const Binding& b) {
        for (size_t i = 0; i < b.names.size(); ++i)
            if (findArray(b.names[i]) != b.ga[i]) return true;
        return false;
    }
    std::shared_ptr<const Binding> snap_;
    std::atomic<int> slot_{-1};
    uint32_t seen_gen_ = 0;
};

// 4-point cubic Hermite (Catmull-Rom) interpolation for artifact-free playback and scratching
inline float cubicRead(const t_word* v, int n, double pos, bool lp, int s0, int s1) {
    if (!v || n <= 0) return 0.0f;
    const double fp = std::floor(pos);
    const int i0 = static_cast<int>(fp);
    const float t = static_cast<float>(pos - fp);
    auto at = [&](int idx) -> float {
        if (lp && s1 > s0) {
            const int len = s1 - s0;
            int r = (idx - s0) % len;
            if (r < 0) r += len;
            idx = s0 + r;
        }
        return v[std::clamp(idx, 0, n - 1)].w_float;
    };
    const float y0 = at(i0 - 1);
    const float y1 = at(i0);
    const float y2 = at(i0 + 1);
    const float y3 = at(i0 + 2);
    const float c0 = y1;
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

// Cached peak columns for compact waveform views (Pd thread only, never audio thread)
struct MiniWave {
    std::vector<float> mn, mx;
    int cols = 0;
    int frames = 0;
    const void* last_node = nullptr;
    uint32_t last_gen = 0;
    uint64_t last_wc = 0;
    uint64_t last_fp = 0;
    std::vector<t_garray*> last_ga;

    bool empty() const { return frames <= 0 || mn.empty(); }

    static uint64_t fingerprint(const Binding& b, int nframes) {
        uint64_t h = static_cast<uint64_t>(nframes) * 1099511628211ULL;
        h ^= static_cast<uint64_t>(b.channels()) + 0x9e3779b97f4a7c15ULL;
        if (b.ga.empty() || nframes <= 0) return h;
        const Chan c0 = chanOf(b.ga[0]);
        if (!c0.v || c0.n <= 0) return h;
        constexpr int kProbes = 24;
        const int lim = std::min(nframes, c0.n);
        for (int i = 0; i < kProbes; ++i) {
            const int idx = (lim > 1) ? static_cast<int>(static_cast<int64_t>(i) * (lim - 1) / (kProbes - 1)) : 0;
            uint32_t bits = 0;
            const float v = c0.v[idx].w_float;
            std::memcpy(&bits, &v, sizeof(bits));
            h ^= static_cast<uint64_t>(bits) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        }
        return h;
    }

    bool refresh(const Binding* b, int want_cols, bool force = false) {
        want_cols = std::clamp(want_cols, 16, 1024);
        if (!b || !b->ok() || b->frames() <= 0) {
            const bool had = !mn.empty() || frames > 0;
            mn.clear();
            mx.clear();
            cols = 0;
            frames = 0;
            last_node = nullptr;
            last_gen = 0;
            last_wc = 0;
            last_fp = 0;
            last_ga.clear();
            return had;
        }
        const int nframes = b->frames();
        const uint32_t gen = b->node ? b->node->gen.load(std::memory_order_relaxed) : 0;
        const uint64_t wc = b->node ? b->node->write_count.load(std::memory_order_relaxed) : 0;
        const uint64_t fp = fingerprint(*b, nframes);
        if (!force && want_cols == cols && nframes == frames && b->node.get() == last_node &&
            gen == last_gen && wc == last_wc && fp == last_fp && b->ga == last_ga) {
            return false;
        }
        last_node = b->node.get();
        last_gen = gen;
        last_wc = wc;
        last_fp = fp;
        last_ga = b->ga;
        cols = want_cols;
        frames = nframes;
        mn.assign(static_cast<size_t>(want_cols), 0.0f);
        mx.assign(static_cast<size_t>(want_cols), 0.0f);

        Chan ch[kMaxChannels];
        const int nc = std::min(b->channels(), kMaxChannels);
        int valid = 0;
        for (int c = 0; c < nc; ++c) {
            const Chan s = chanOf(b->ga[static_cast<size_t>(c)]);
            if (s.v && s.n > 0) ch[valid++] = s;
        }
        if (valid == 0) return true;

        for (int x = 0; x < want_cols; ++x) {
            const int64_t a = static_cast<int64_t>(nframes) * x / want_cols;
            const int64_t e = std::max<int64_t>(a + 1, static_cast<int64_t>(nframes) * (x + 1) / want_cols);
            const int64_t step = std::max<int64_t>(1, (e - a) / 64);
            float lo = 1e9f, hi = -1e9f;
            for (int c = 0; c < valid; ++c) {
                const int64_t lim = std::min<int64_t>(e, ch[c].n);
                for (int64_t i = a; i < lim; i += step) {
                    const float v = ch[c].v[i].w_float;
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
            }
            if (lo > hi) lo = hi = 0.0f;
            mn[static_cast<size_t>(x)] = lo;
            mx[static_cast<size_t>(x)] = hi;
        }
        return true;
    }
};

}  // namespace buffer
}  // namespace gramsci

#endif
