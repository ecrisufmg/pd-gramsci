/**
 * @file fdn_reverb_tilde.cpp
 * @brief gr.spat.fdn.reverb~ (alias gr.fdn.reverb~) - feedback delay network reverberator for any number of channels,
 *        including Ambisonics, with a graphical editor of the reverberation time per band
 *
 * Origin: adapted from the FdnReverb of the IEM Plug-in Suite (GPL-3.0); see src/core/gr_fdn.h and
 * src/objects/NOTICE.md.
 *
 * [gr.spat.fdn.reverb~ <t60>]: one signal inlet with any number of channels (up to 256), one multichannel signal outlet
 * with as many (or "outs") channels and a control outlet. The network has N delay lines (4..256, a power of two) fed
 * through a Hadamard matrix; input channel c enters line (c % N) and output channel m takes line (m % N), so a
 * multichannel bus (Ambisonics ACN) leaves the object with the same channel order and a decorrelated, diffuse tail.
 *
 * - Main controls: "mix <0..1>" (dry/wet, equal power; a float does the same; "wet" is an alias), "size <0.1..2>"
 *   (room size: scales all the delay lengths, 1 = the reference room; changes glide without clicks), "t60 <s>"
 *   (reverberation time of the mid band) and "freeze 0|1" (the network keeps what it holds).
 * - Decay bands (up to 8), as the bands of gr.filter_ctl: lowshelf, peak or highshelf, each with a frequency, a T60
 *   multiplier "mul" (T60 there = t60 * mul) and a Q. A narrow peak with mul above 1 rings (a resonance). The bands that
 *   lengthen the decay are scaled down together where they would add up past 90 s.
 *   "band <i> <type> <Hz> <mul> [q] [on|off]", "add [type Hz mul q]", "remove [i]", "select <i>", and for the selected
 *   band "type", "freq", "mul", "q", "on"; "bands <type Hz mul q ...>" sets the whole list. The old "lowfreq",
 *   "lowmul", "highfreq", "highmul" act on the first low and high shelf.
 * - Loop filter: "hporder 0|1|2|3" (off, 6, 12, 24 dB/oct), "hpfreq", "hpq".
 * - Network: "lines" (number of delay lines; 0 = chosen from the channels), "moddepth" (ms) and "modrate" (Hz).
 * - Output: "gain" (of the tail), "fadein" (0..1: the tail builds up; 0 = off), "outs" (output channels, 0 = as many
 *   as inputs), "norm none|sn3d|n3d|maxn" (weights of a diffuse Ambisonics tail), "ord <0..8|auto>" (the order of the
 *   bus: (order + 1)^2 channels, 3 by default; extra inputs are dropped, missing ones are silent). "clear" empties the
 *   delay lines.
 * - Interface: the T60 over the frequency (log, 20 Hz..20 kHz, 0.1..60 s) with one numbered handle per band: drag it
 *   (frequency and T60), Shift + drag (Q), double click (on/off), Alt + click (remove); the selected band shows its
 *   bandwidth as a selection (drag an edge, Shift + drag inside to move it); a click inside another band's bandwidth
 *   selects it; double click on empty space adds a peak; dragging empty space up or down changes the T60 of the whole
 *   curve. The band bar edits the selected band; the bar below: freeze, Mix, Size and T60 (drag sideways or up and down;
 *   shift = fine; double click = default). The badge in the header shows the Ambisonics order and opens its menu.
 * - Messages out (right outlet): after "bang": channels <in> <out>, ord, norm, lines, size, t60, mix, freeze, the
 *   bands and the selection; "t60at <Hz>" answers "t60at <Hz> <s>" with the T60 the network gives at that frequency.
 */

#include "gramsci.hpp"
#include "gr_amb.h"
#include "gr_fdn.h"
#include "gr_ordbadge.h"
#include "gr_transport.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {

namespace fdn = gramsci::fdn;
namespace ob = gramsci::ordbadge;

const char* const kTypeNames[3] = {"lowshelf", "peak", "highshelf"};

bool parseType(const std::string& s, int& out) {
    for (int i = 0; i < 3; ++i)
        if (s == kTypeNames[i]) { out = i; return true; }
    if (s == "low" || s == "ls") { out = fdn::LowShelf; return true; }
    if (s == "high" || s == "hs") { out = fdn::HighShelf; return true; }
    if (s == "eq" || s == "resonance" || s == "res") { out = fdn::Peak; return true; }
    return false;
}

}  // namespace

class GrFdnReverb : public gramsci::Object<GrFdnReverb> {
public:
    using Color = gramsci::Color;

    static constexpr float kFMin = 20.0f, kFMax = 20000.0f;     // frequency axis
    static constexpr float kTMin = 0.1f, kTMax = 60.0f;         // T60 axis
    static constexpr float kMulMin = 0.05f, kMulMax = 10.0f;
    static constexpr float kNodeMinDb = -60.0f, kNodeMaxDb = 12.0f;   // per-node output-tap gain
    static constexpr int kPoints = 200;
    static constexpr float kMinWidth = 240.0f, kMinHeight = 110.0f;
    static constexpr float kDefT60 = 5.0f, kDefMix = 0.5f, kDefSize = 1.0f;
    static constexpr int kDefOrd = 3;
    static constexpr const char* kName = "gr.amb.fdnreverb~";

    enum class Drag { None, Node, NodeQ, EdgeLo, EdgeHi, Window, Relative, Freq, Mul, Q, Mix, Size, T60 };
    enum class Item { None, BandPrev, BandNext, Power, TypePrev, TypeName, TypeNext, Freq, Mul, Q, Add, Remove,
                      Freeze, Mix, Size, T60 };
    struct Slot { Item id; float x, w; };
    struct Lay { float px, py, pw, ph, headerH, bandY, bandH, barY, barH; };

    // control copy of the parameters (guarded by the state mutex); the DSP reads its own copy (publish)
    fdn::Params P;
    int selected = 0;
    int outs = 0;                        // output channels; 0 = as many as the inputs
    int ord = kDefOrd;                   // Ambisonics order (with norm sn3d/n3d/maxn); -1 = from the input
    int ord_args = kDefOrd, amb_args = 0;  // as typed in the box (changes are saved with the patch)
    int nsig = 0;                        // channels arriving at the inlet
    int nin = 0, nout = 0;               // channels of the last DSP setup (nin: taken from the inlet)
    float sr = 48000.0f;
    std::string declared_spec;           // "Bands" property as last shown
    std::string declared_nodes;          // "Node gains" property as last shown

    // DSP
    fdn::Reverb reverb;
    fdn::Params pub;
    std::atomic<uint32_t> version{1};
    std::atomic_flag pub_lock = ATOMIC_FLAG_INIT;
    uint32_t seen = 0;
    std::atomic<bool> clear_req{false};
    int block = 64;
    t_sample* in_vec = nullptr;
    t_sample* out_vec = nullptr;
    std::vector<const float*> in_ptr;
    std::vector<float*> out_ptr;
    std::vector<float> scratch;
    int reported_in = -1, reported_out = -1, reported_sig = -1;
    t_clock* info_clock = nullptr;
    bool warned_fold = false;

    // drawing and mouse
    std::vector<std::pair<float, float>> curve;   // (Hz, T60 in s), sorted by frequency
    std::vector<float> handle_t;                  // T60 at each band's handle
    Drag drag = Drag::None;
    fdn::Band drag_band;                 // the selected band when a drag began
    float drag_t = 1.0f;                 // its handle's T60 then
    int hover = -1, hover_edge = 0;
    float press_x = 0.0f, press_y = 0.0f, drag_factor = 1.0f, start_a = 0.0f;
    std::chrono::steady_clock::time_point last_click{};
    float last_click_x = -100.0f, last_click_y = -100.0f;
    ob::Menu menu;
    Color c_bg, c_header, c_border, c_grid, c_text, c_curve, c_node_ink, c_hl, c_bar, c_bar_ink, c_warn, c_on;

    ~GrFdnReverb() {
        stopRenderWorker();
        if (info_clock) clock_free(info_clock);
    }

    static bool alike(const Color& a, const Color& b) {
        const int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
        return dr * dr + dg * dg + db * db < 60 * 60;
    }

    void onTheme(const gramsci::theme::Theme& t) {
        const gramsci::transport::Look look = gramsci::transport::lookFrom(t);
        c_bg = t.well;  c_header = t.surface;  c_border = t.border;  c_grid = t.grid;
        c_text = t.text;  c_curve = t.graph;  c_node_ink = gramsci::theme::contrastInk(t.graph);
        c_hl = alike(t.led, t.graph) ? t.text : t.led;
        c_bar = look.bar;  c_bar_ink = look.icon;
        c_warn = t.rec;  c_on = look.play;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        P.t60 = clampf(p.getFloat("t60", p.getPositionalFloat(0, kDefT60)), 0.05f, kTMax);
        P.mix = clampf(p.getFloat("mix wet", kDefMix), 0.0f, 1.0f);
        P.roomSize = clampf(p.getFloat("size", kDefSize), fdn::kMinRoomSize, fdn::kMaxRoomSize);
        P.gain = clampf(p.getFloat("gain", 1.0f), 0.0f, 16.0f);
        P.fadeIn = clampf(p.getFloat("fadein", 0.1f), 0.0f, 1.0f);
        P.freeze = p.getBool("freeze", false);
        // bands: a list, or the two shelves of before
        const std::vector<gramsci::AtomValue> spec = p.getValues("bands");
        std::vector<fdn::Band> parsed;
        if (!spec.empty() && parseBands(spec, parsed)) setBands(parsed);
        if (p.has("q")) {
            for (int i = 0; i < P.nbands; ++i)
                if (P.band[i].type != fdn::Peak) P.band[i].q = clampf(p.getFloat("q", 0.5f), 0.1f, 0.707f);
        }
        if (p.has("lowfreq")) shelf(fdn::LowShelf).freq = clampf(p.getFloat("lowfreq", 100.0f), kFMin, kFMax);
        if (p.has("lowmul")) shelf(fdn::LowShelf).mul = clampf(p.getFloat("lowmul", 1.0f), kMulMin, kMulMax);
        if (p.has("highfreq")) shelf(fdn::HighShelf).freq = clampf(p.getFloat("highfreq", 2000.0f), kFMin, kFMax);
        if (p.has("highmul")) shelf(fdn::HighShelf).mul = clampf(p.getFloat("highmul", 0.5f), kMulMin, kMulMax);
        selected = std::clamp(static_cast<int>(p.getFloat("select", 0.0f)), 0, P.nbands - 1);
        P.hpOrder = hpIndex(p.getString("hporder hpslope", "off"));
        if (p.getFloat("hporder", -1.0f) >= 0.0f) P.hpOrder = std::clamp(static_cast<int>(p.getFloat("hporder", 0.0f)), 0, 3);
        P.hpFreq = clampf(p.getFloat("hpfreq", 20.0f), kFMin, 2000.0f);
        P.hpQ = clampf(p.getFloat("hpq", 0.7f), 0.1f, 0.9f);
        P.lines = linesValue(p.getFloat("lines", 64.0f));
        P.modDepth = clampf(p.getFloat("moddepth", 0.0f), 0.0f, fdn::kMaxModMs);
        P.modRate = clampf(p.getFloat("modrate", 0.5f), 0.05f, 10.0f);
        {
            const std::vector<gramsci::AtomValue> ng = p.getValues("nodes nodegain");
            if (!ng.empty()) nodeGainParse(ng, false);
        }
        outs = std::clamp(static_cast<int>(p.getFloat("outs", 0.0f)), 0, fdn::kMaxChannels);
        const std::string nm = p.getString("norm", "none");
        P.amb = nm == "sn3d" ? 1 : nm == "n3d" ? 2 : nm == "maxn" ? 3 : 0;
        ord = p.getString("ord order") == "auto" ? -1
                                                 : std::clamp(static_cast<int>(p.getFloat("ord order", static_cast<float>(kDefOrd))), 0, gramsci::amb::kMaxOrder);
        ord_args = ord;
        amb_args = P.amb;
        setGuiFps(std::clamp(p.getFloat("guifps fps", 20.0f), 1.0f, 120.0f));
        sr = std::max(1.0f, sys_getsr());

        useTheme(p);
        createDspOutlets(1, 1);
        hdr.inlets = 1;
        if (expanded) setSize(width(), static_cast<int>(kMinHeight));
        expanded_h = std::max(height(), static_cast<int>(kMinHeight));
        setResizable(true, static_cast<int>(kMinWidth), 17, false);
        setSize(std::max(kMinWidth, p.getFloat("width w", 420.0f)), std::max(kMinHeight, p.getFloat("height h", 220.0f)));
        info_clock = clock_new(this, reinterpret_cast<t_method>(&GrFdnReverb::onInfoTick));
        updateCurve();
        publish();
    }

    // -------------------------------------------------------------------- DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        sr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0f;
        const t_signal* in = sp[0];
        block = in->s_n;
        nsig = std::clamp(in->s_nchans, 1, fdn::kMaxChannels);
        nin = wantedInputs(nsig);
        nout = outs > 0 ? outs : nin;
        in_vec = in->s_vec;
        signal_setmultiout(&sp[1], nout);
        out_vec = sp[1]->s_vec;
        in_ptr.assign(static_cast<size_t>(nin), nullptr);
        out_ptr.assign(static_cast<size_t>(nout), nullptr);
        for (int c = 0; c < nout; ++c) out_ptr[static_cast<size_t>(c)] = out_vec + static_cast<size_t>(c) * static_cast<size_t>(block);
        scratch.assign(static_cast<size_t>(nin) * static_cast<size_t>(block), 0.0f);
        for (int c = 0; c < nin; ++c) in_ptr[static_cast<size_t>(c)] = scratch.data() + static_cast<size_t>(c) * static_cast<size_t>(block);
        reverb.apply(pub, nin, nout, static_cast<double>(sr));
        seen = version.load(std::memory_order_acquire);
        updateCurve();
        repaint(gramsci::LAYER_ALL);
        if (nin != reported_in || nout != reported_out || nsig != reported_sig) clock_delay(info_clock, 0.0);   // no output from inside the setup
        dsp_add(&GrFdnReverb::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrFdnReverb*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const uint32_t v = version.load(std::memory_order_acquire);
        if (v != seen && !pub_lock.test_and_set(std::memory_order_acquire)) {
            const fdn::Params local = pub;
            pub_lock.clear(std::memory_order_release);
            seen = v;
            reverb.apply(local, nin, nout, static_cast<double>(sr));
        }
        if (clear_req.exchange(false)) reverb.clear();
        // a fixed order takes its own channels: extra inputs are dropped, missing ones stay silent (zeros)
        std::memcpy(scratch.data(), in_vec, static_cast<size_t>(std::min(nin, nsig)) * static_cast<size_t>(block) * sizeof(t_sample));
        reverb.process(in_ptr.data(), out_ptr.data(), block);
    }

    // hands the parameters to the DSP (the control side holds the state mutex)
    void publish() {
        while (pub_lock.test_and_set(std::memory_order_acquire)) {}
        pub = P;
        pub_lock.clear(std::memory_order_release);
        version.fetch_add(1, std::memory_order_release);
    }

    // ------------------------------------------------------------------ bands
    fdn::Band& current() { return P.band[selected]; }
    const fdn::Band& current() const { return P.band[selected]; }

    static fdn::Band clamped(fdn::Band b) {
        b.type = std::clamp(b.type, 0, 2);
        b.freq = clampf(b.freq, kFMin, kFMax);
        b.mul = clampf(b.mul, kMulMin, kMulMax);
        b.q = clampf(b.q, 0.1f, fdn::maxQ(b.type));
        return b;
    }

    void setBands(const std::vector<fdn::Band>& v) {
        P.nbands = std::clamp(static_cast<int>(v.size()), 1, fdn::kMaxBands);
        for (int i = 0; i < P.nbands; ++i) P.band[i] = clamped(v[static_cast<size_t>(i)]);
        selected = std::clamp(selected, 0, P.nbands - 1);
    }

    // the first shelf of that type; made when there is none
    fdn::Band& shelf(int type) {
        for (int i = 0; i < P.nbands; ++i)
            if (P.band[i].type == type) return P.band[i];
        if (P.nbands < fdn::kMaxBands) {
            P.band[P.nbands] = fdn::Band{type, type == fdn::LowShelf ? 100.0f : 2000.0f, 1.0f, 0.5f, true};
            return P.band[P.nbands++];
        }
        return P.band[type == fdn::LowShelf ? 0 : P.nbands - 1];
    }

    bool parseBands(const std::vector<gramsci::AtomValue>& in, std::vector<fdn::Band>& out) {
        out.clear();
        size_t i = 0;
        while (i < in.size()) {
            fdn::Band b;
            if (!in[i].is_symbol || !parseType(in[i].raw, b.type)) {
                pd_error(&hdr.pd, "[%s] unknown band type '%s' (lowshelf, peak, highshelf)", kName, in[i].raw.c_str());
                return false;
            }
            ++i;
            b.q = b.type == fdn::Peak ? 4.0f : 0.5f;
            float* fields[3] = {&b.freq, &b.mul, &b.q};
            for (int k = 0; k < 3 && i < in.size() && !in[i].is_symbol; ++k) *fields[k] = in[i++].f;
            if (i < in.size() && in[i].is_symbol && (in[i].raw == "on" || in[i].raw == "off")) b.on = in[i++].raw == "on";
            if (static_cast<int>(out.size()) >= fdn::kMaxBands) {
                pd_error(&hdr.pd, "[%s] at most %d bands", kName, fdn::kMaxBands);
                break;
            }
            out.push_back(clamped(b));
        }
        return !out.empty();
    }

    std::string specText() const {
        std::string s;
        char b[64];
        for (int i = 0; i < P.nbands; ++i) {
            const fdn::Band& x = P.band[i];
            std::snprintf(b, sizeof b, "%s%s %g %g %g%s", i ? " " : "", kTypeNames[x.type], static_cast<double>(x.freq),
                          static_cast<double>(x.mul), static_cast<double>(x.q), x.on ? "" : " off");
            s += b;
        }
        return s;
    }

    // ------------------------------------------------------------- node gains (per FDN line)
    static float nodeFromDb(float db) { return static_cast<float>(std::pow(10.0f, db / 20.0f)); }

    void nodeGainEnsure(int n) {
        if (static_cast<int>(P.nodeGain.size()) != n) P.nodeGain.assign(static_cast<size_t>(n), 1.0f);
    }

    void nodeGainSet(int i, float db) {
        nodeGainEnsure(lines());
        if (i < 0 || i >= static_cast<int>(P.nodeGain.size())) { pd_error(&hdr.pd, "[%s] node %d: out of the %d lines", kName, i, lines()); return; }
        P.nodeGain[static_cast<size_t>(i)] = nodeFromDb(std::clamp(db, kNodeMinDb, kNodeMaxDb));
    }

    void nodeGainAll(float db) {
        P.nodeGain.assign(static_cast<size_t>(lines()), nodeFromDb(std::clamp(db, kNodeMinDb, kNodeMaxDb)));
    }

    std::string nodeText(bool asDb) const {
        std::string s;
        char b[32];
        for (size_t i = 0; i < P.nodeGain.size(); ++i) {
            if (asDb) std::snprintf(b, sizeof b, "%s%g", i ? " " : "", static_cast<double>(20.0f * std::log10(std::max(1e-6f, P.nodeGain[i]))));
            else std::snprintf(b, sizeof b, "%s%g", i ? " " : "", static_cast<double>(P.nodeGain[i]));
            s += b;
        }
        return s;
    }

    bool nodeGainParse(const std::vector<gramsci::AtomValue>& in, bool asDb) {
        std::vector<float> v;
        v.reserve(in.size());
        for (const auto& a : in) {
            if (a.is_symbol) return false;      // a text field with words ("abc def") is rejected, not kept as 1
            v.push_back(asDb ? nodeFromDb(a.f) : a.f);
        }
        if (v.empty() || static_cast<int>(v.size()) > fdn::kMaxSize) return false;
        P.nodeGain = std::move(v);
        return true;
    }

    bool nodeGainAny(const std::string& sel, int argc, t_atom* argv) {
        if (sel == "nodes") {                       // "nodes nb | n1 [n2 ...]" or a dB list
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && std::string(atom_getsymbol(argv)->s_name) == "db") {
                if (!nodeGainParse(values(argc - 1, argv + 1), true)) pd_error(&hdr.pd, "[%s] nodes db: one or more gains", kName);
                nodeGainChanged();
                return true;
            }
            const std::vector<gramsci::AtomValue> in = values(argc, argv);
            if (in.empty()) return true;
            if (in.size() == 1 && !in[0].is_symbol) { nodeGainAll(in[0].f); nodeGainChanged(); return true; }
            if (!nodeGainParse(in, false)) pd_error(&hdr.pd, "[%s] nodes: %d to %d gains", kName, 1, fdn::kMaxSize);
            nodeGainChanged();
            return true;
        }
        if (sel == "node") {                        // node <i> <dB> | node <i> (sets 0) | node all <dB>
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && std::string(atom_getsymbol(argv)->s_name) == "all") {
                nodeGainAll(argc >= 2 && argv[1].a_type == A_FLOAT ? atom_getfloat(&argv[1]) : 0.0f);
                nodeGainChanged();
                return true;
            }
            const int i = argc >= 1 && argv[0].a_type == A_FLOAT ? static_cast<int>(atom_getfloat(&argv[0])) : 0;
            nodeGainSet(i, argc >= 2 && argv[1].a_type == A_FLOAT ? atom_getfloat(&argv[1]) : 0.0f);
            nodeGainChanged();
            return true;
        }
        if (sel == "nodegain" || sel == "nodeclear") {   // linear factor (kept for scripting)
            if (sel == "nodeclear" || argc == 0) { nodeGainAll(0.0f); nodeGainChanged(); return true; }
            if (argc == 1 && !(argv[0].a_type == A_SYMBOL)) { nodeGainAll(20.0f * std::log10(std::max(1e-6f, atom_getfloat(argv)))); nodeGainChanged(); return true; }
            if (!nodeGainParse(values(argc, argv), false)) pd_error(&hdr.pd, "[%s] nodegain: a linear factor", kName);
            nodeGainChanged();
            return true;
        }
        return false;
    }

    void nodeGainChanged() {
        updateCurve();          // also keeps the engine's per-node tap in step with the network size
        publish();
        repaint(gramsci::LAYER_ALL);
    }

    // ---------------------------------------------------------- order and channels
    int fixedOrder() const { return P.amb > 0 && ord >= 0 ? ord : -1; }

    int wantedInputs(int arriving) const {
        const int o = fixedOrder();
        return o >= 0 ? gramsci::amb::channelsForOrder(o) : arriving;
    }

    // the inlet brings another number of channels than the order takes
    bool mismatch() const { return nsig > 0 && fixedOrder() >= 0 && nsig != nin; }

    std::string badgeText() const {
        std::string t = ob::text(ord, P.amb == 0, nsig, nin);
        if (nout > 0 && nout != nin) t += " > " + std::to_string(nout) + "ch";
        return t;
    }

    ob::Colors badgeColors() const { return {c_header, c_bg, c_border, c_text, c_hl, c_warn}; }

    // ----------------------------------------------------------------- the curve
    int lines() const {
        return P.lines > 0 ? fdn::pow2Size(P.lines) : fdn::autoSize(std::max(nin, nout > 0 ? nout : outs));
    }

    void updateCurve() {
        const double s = static_cast<double>(sr);
        const int n = lines();
        P.boost = fdn::boostLimit(P, s, fdn::meanTau(P, s, n));
        std::vector<float> fs;
        const double lo = std::log10(static_cast<double>(kFMin)), hi = std::log10(static_cast<double>(kFMax));
        for (int i = 0; i < kPoints; ++i) fs.push_back(static_cast<float>(std::pow(10.0, lo + (hi - lo) * i / (kPoints - 1))));
        // narrow peaks: points at and around each band
        for (int b = 0; b < P.nbands; ++b) {
            const float f = P.band[b].freq;
            for (float k : {1.0f, 0.985f, 1.015f, 0.95f, 1.05f}) fs.push_back(clampf(f * k, kFMin, kFMax));
        }
        std::sort(fs.begin(), fs.end());
        curve.clear();
        for (float f : fs) curve.push_back({f, static_cast<float>(fdn::t60At(P, s, f, n))});
        handle_t.assign(static_cast<size_t>(P.nbands), P.t60);
        for (int b = 0; b < P.nbands; ++b) {
            const fdn::Band& x = P.band[b];
            // shelves: the handle shows the plateau beyond the corner; peaks: the top
            const double f = x.type == fdn::LowShelf ? x.freq * 0.5 : x.type == fdn::HighShelf ? x.freq * 2.0 : x.freq;
            handle_t[static_cast<size_t>(b)] = x.on ? static_cast<float>(fdn::t60At(P, s, std::clamp(f, 20.0, 20000.0), n)) : P.t60 * x.mul;
        }
    }

    bool expanded = true;
    int expanded_h = 0;

    void setExpanded(bool exp) {
        if (expanded == exp) return;
        if (!exp) expanded_h = std::max(height(), static_cast<int>(kMinHeight));
        expanded = exp;
        setSize(width(), exp ? std::max(expanded_h, static_cast<int>(kMinHeight)) : 17);
        repaint(gramsci::LAYER_ALL);
    }

    // --------------------------------------------------------------- geometry
    Lay lay() const {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        Lay L;
        L.headerH = (!expanded || H >= 80.0f) ? 17.0f : 0.0f;
        L.barH = (expanded && H >= 100.0f) ? 22.0f : 0.0f;
        L.barY = H - L.barH - 1.0f;
        L.bandH = (expanded && H >= 140.0f) ? 22.0f : 0.0f;
        L.bandY = L.barY - L.bandH;
        L.px = 6.0f;
        L.pw = std::max(10.0f, W - 12.0f);
        L.py = L.headerH > 0.0f ? L.headerH + 3.0f : 4.0f;
        const float bottom = (L.barH > 0.0f ? L.bandY : H) - 3.0f;
        L.ph = std::max(10.0f, bottom - L.py);
        return L;
    }

    static float fToU(float f) {
        return (std::log10(std::clamp(f, kFMin, kFMax)) - std::log10(kFMin)) / (std::log10(kFMax) - std::log10(kFMin));
    }
    static float uToF(float u) {
        return std::pow(10.0f, std::log10(kFMin) + std::clamp(u, 0.0f, 1.0f) * (std::log10(kFMax) - std::log10(kFMin)));
    }
    static float tToV(float t) {
        return (std::log10(std::clamp(t, kTMin, kTMax)) - std::log10(kTMin)) / (std::log10(kTMax) - std::log10(kTMin));
    }
    static float vToT(float v) {
        return std::pow(10.0f, std::log10(kTMin) + std::clamp(v, 0.0f, 1.0f) * (std::log10(kTMax) - std::log10(kTMin)));
    }
    static float px(const Lay& L, float f) { return L.px + fToU(f) * L.pw; }
    static float py(const Lay& L, float t) { return L.py + (1.0f - tToV(t)) * L.ph; }
    static float xToF(const Lay& L, float x) { return uToF((x - L.px) / L.pw); }
    static float yToT(const Lay& L, float y) { return vToT(1.0f - (y - L.py) / L.ph); }

    void handlePos(const Lay& L, int b, float& x, float& y) const {
        x = px(L, P.band[b].freq);
        const float t = b < static_cast<int>(handle_t.size()) ? handle_t[static_cast<size_t>(b)] : P.t60;
        y = std::clamp(py(L, t), L.py, L.py + L.ph);
    }

    int handleAt(const Lay& L, float mx, float my) const {
        int best = -1;
        float bestD = 9.0f * 9.0f;
        for (int b = 0; b < P.nbands; ++b) {
            float x, y;
            handlePos(L, b, x, y);
            float d = (mx - x) * (mx - x) + (my - y) * (my - y);
            if (b == selected) d *= 0.6f;
            if (d <= bestD) { bestD = d; best = b; }
        }
        return best;
    }

    // bandwidth of a Q, in octaves (and back)
    static float qToOctaves(float q) { return static_cast<float>(2.0 / std::log(2.0) * std::asinh(1.0 / (2.0 * q))); }
    static float octavesToQ(float oct) { return static_cast<float>(1.0 / (2.0 * std::sinh(std::log(2.0) * 0.5 * oct))); }

    void edgesOf(const Lay& L, int b, float& x0, float& x1) const {
        const fdn::Band& x = P.band[b];
        const float half = std::pow(2.0f, qToOctaves(x.q) * 0.5f);
        x0 = px(L, x.freq / half);
        x1 = px(L, x.freq * half);
    }

    // 1: the low edge of the selected band, 2: the high edge, 0: none (as the ends of a selection in gr.buf~)
    int hitEdge(const Lay& L, float x, float y) const {
        if (y < L.py || y > L.py + L.ph) return 0;
        float x0, x1;
        edgesOf(L, selected, x0, x1);
        auto close = [&](float e) { return e > L.px - 1.0f && e < L.px + L.pw + 1.0f && std::abs(x - e) <= 5.0f; };
        const bool lo = close(x0), hi = close(x1);
        if (lo && hi) return std::abs(x - x0) <= std::abs(x - x1) ? 1 : 2;
        return lo ? 1 : hi ? 2 : 0;
    }

    bool insideWidth(const Lay& L, int b, float x) const {
        float x0, x1;
        edgesOf(L, b, x0, x1);
        return x >= x0 && x <= x1;
    }

    // the band whose bandwidth holds x (the nearest centre when several do), or -1
    int bandAtX(const Lay& L, float x) const {
        int best = -1;
        float bd = 1e9f;
        for (int b = 0; b < P.nbands; ++b) {
            if (!insideWidth(L, b, x)) continue;
            const float d = std::abs(x - px(L, P.band[b].freq));
            if (d < bd) { bd = d; best = b; }
        }
        return best;
    }

    // band bar: the scheme of gr.filter_ctl
    std::vector<Slot> bandSlots() const {
        std::vector<Slot> v;
        const float W = static_cast<float>(width());
        const float fs = 8.0f;
        float x = 6.0f;
        auto add = [&](Item id, float w) {
            v.push_back({id, x, w});
            x += w;
        };
        add(Item::BandPrev, 11.0f);
        add(Item::None, textWidth("8/8", fs) + 6.0f);
        add(Item::BandNext, 11.0f);
        x += 7.0f;
        const float type_w = textWidth("highshelf", fs) + 6.0f;
        const float fw = textWidth("F 20.0k", fs) + 10.0f;
        const float mw = textWidth("T x10.00", fs) + 10.0f;
        const float qw = textWidth("Q 40.0", fs) + 10.0f;
        if (W >= x + 20.0f + type_w + 22.0f + fw + mw + qw + 40.0f) { add(Item::Power, 14.0f); x += 6.0f; }
        add(Item::TypePrev, 11.0f);
        add(Item::TypeName, type_w);
        add(Item::TypeNext, 11.0f);
        x += 6.0f;
        if (x + fw <= W - 44.0f) add(Item::Freq, fw);
        if (x + mw <= W - 44.0f) add(Item::Mul, mw);
        if (x + qw <= W - 44.0f) add(Item::Q, qw);
        v.push_back({Item::Add, W - 38.0f, 14.0f});
        v.push_back({Item::Remove, W - 20.0f, 14.0f});
        return v;
    }

    // global bar: freeze, then three equal value fields
    std::vector<Slot> barSlots() const {
        std::vector<Slot> v;
        const float W = static_cast<float>(width());
        const float gap = 4.0f, left = 4.0f;
        const float fw = std::min(64.0f, 20.0f + textWidth("Freeze", 8.5f) + 8.0f);
        v.push_back({Item::Freeze, left, fw});
        const float cw = (W - left - 4.0f - fw - gap * 3.0f) / 3.0f;
        float x = left + fw + gap;
        for (Item it : {Item::Mix, Item::Size, Item::T60}) {
            v.push_back({it, x, cw});
            x += cw + gap;
        }
        return v;
    }

    static std::string fmtT(float t) {
        char b[24];
        std::snprintf(b, sizeof b, t < 10.0f ? "%.2g s" : "%.3g s", static_cast<double>(t));
        return b;
    }
    static std::string fmtF(float f) {
        char b[24];
        if (f >= 1000.0f) std::snprintf(b, sizeof b, f >= 10000.0f ? "%.1fk" : "%.2fk", static_cast<double>(f) / 1000.0);
        else std::snprintf(b, sizeof b, "%.0f", static_cast<double>(f));
        return b;
    }

    // ---------------------------------------------------------------- drawing
    void drawGrid(gramsci::Graphics& g, const Lay& L) const {
        for (float dec = 10.0f; dec <= kFMax; dec *= 10.0f)
            for (int m : {1, 2, 5}) {
                const float f = dec * static_cast<float>(m);
                if (f < kFMin || f > kFMax) continue;
                g.setColor(c_grid.withAlpha(m == 1 ? 0.9f : 0.4f));
                g.drawLine(px(L, f), L.py, px(L, f), L.py + L.ph, 1.0f);
            }
        for (float dec = 0.1f; dec <= kTMax; dec *= 10.0f)
            for (int m : {1, 2, 5}) {
                const float t = dec * static_cast<float>(m);
                if (t < kTMin || t > kTMax) continue;
                g.setColor(c_grid.withAlpha(m == 1 ? 0.9f : 0.4f));
                g.drawLine(L.px, py(L, t), L.px + L.pw, py(L, t), 1.0f);
            }
    }

    void drawLevelLabels(gramsci::Graphics& g, const Lay& L) const {
        if (L.ph < 40.0f || L.pw < 100.0f) return;
        for (float t : {0.1f, 1.0f, 10.0f}) {
            const std::string s = t < 1.0f ? "0.1 s" : std::to_string(static_cast<int>(t)) + " s";
            const float tw = textWidth(s, 7.5f);
            g.setColor(c_text.withAlpha(0.75f));
            drawTextCY(g, s, L.px + L.pw - tw - 2.0f, std::clamp(py(L, t) - 5.0f, L.py + 5.0f, L.py + L.ph - 5.0f), tw + 4.0f, 7.5f);
        }
    }

    void drawHeader(gramsci::Graphics& g, const Lay& L) const {
        const float W = static_cast<float>(width());
        const float cy = L.headerH * 0.5f;
        g.setColor(c_header);
        g.fillRoundedRect(1.0f, 1.0f, W - 2.0f, L.headerH - (expanded ? 0.0f : 2.0f), 5.0f);
        if (expanded) {
            g.setColor(c_border.withAlpha(0.5f));
            g.drawLine(1.0f, L.headerH, W - 1.0f, L.headerH, 1.0f);
        }

        const ob::Box bb = ob::badgeBox(*this, W - 22.0f, L.headerH, badgeText());
        float x = 8.0f;
        // the class name stays whole; the rest of the header is abbreviated
        x += drawObjectName(g, kName, x, cy, 8.5f, c_text, c_header);
        const std::string rest = "  [" + std::to_string(P.nbands) + "]  " + std::to_string(lines()) + "L";
        const float rw = textWidth(rest, 8.0f);
        if (x + rw + 8.0f < bb.x) {
            g.setColor(c_text.withAlpha(0.7f));
            drawTextCY(g, rest, x, cy, rw + 4.0f, 8.0f);
            x += rw;
        }
        ob::drawBadge(*this, g, bb, badgeText(), mismatch(), menu.open, badgeColors());
        g.setColor(c_text.withAlpha(0.75f));
        const float d = expanded ? 1.8f : -1.8f;
        g.drawLine(W - 14.0f, cy + d, W - 11.0f, cy - d, 1.4f);
        g.drawLine(W - 11.0f, cy - d, W - 8.0f, cy + d, 1.4f);

        // frequency labels where they do not collide: decades first
        std::vector<std::pair<float, float>> used{{0.0f, x + 8.0f}, {bb.x - 4.0f, W}};
        for (int m : {1, 5, 2})
            for (float dec = 100.0f; dec <= kFMax; dec *= 10.0f) {
                const float f = dec * static_cast<float>(m);
                if (f < kFMin || f > kFMax) continue;
                const std::string s = f >= 1000.0f ? std::to_string(static_cast<int>(f / 1000.0f)) + "k" : std::to_string(static_cast<int>(f));
                const float tw = textWidth(s, 7.5f);
                const float lx = std::clamp(px(L, f) - tw * 0.5f, L.px, L.px + L.pw - tw);
                bool free = true;
                for (const auto& u : used) free = free && (lx + tw + 4.0f < u.first || lx > u.second + 4.0f);
                if (!free) continue;
                used.push_back({lx, lx + tw});
                g.setColor(c_text.withAlpha(0.65f));
                drawTextCY(g, s, lx, cy, tw + 4.0f, 7.5f);
            }
    }

    // the bandwidth of the selected band, as the selection of gr.buf~: tinted area, lines and grab tabs
    void drawSelection(gramsci::Graphics& g, const Lay& L) const {
        float x0, x1;
        edgesOf(L, selected, x0, x1);
        const float a = std::clamp(x0, L.px, L.px + L.pw), z = std::clamp(x1, L.px, L.px + L.pw);
        if (z > a) {
            g.setColor(c_hl.withAlpha(drag == Drag::Window ? 0.2f : 0.1f));
            g.fillRect(a, L.py, z - a, L.ph);
        }
        int k = 0;
        for (const float ex : {x0, x1}) {
            ++k;
            if (ex < L.px || ex > L.px + L.pw) continue;
            const bool hot = hover_edge == k || (k == 1 && drag == Drag::EdgeLo) || (k == 2 && drag == Drag::EdgeHi);
            g.setColor(c_hl.withAlpha(hot ? 1.0f : 0.65f));
            g.drawLine(ex, L.py, ex, L.py + L.ph, hot ? 2.0f : 1.2f);
            g.fillRect(ex - 2.0f, L.py, 4.0f, 6.0f);
        }
    }

    void drawNodes(gramsci::Graphics& g, const Lay& L) const {
        std::vector<int> order;
        for (int b = 0; b < P.nbands; ++b)
            if (b != selected) order.push_back(b);
        order.push_back(selected);
        for (int b : order) {
            const fdn::Band& x = P.band[b];
            float hx, hy;
            handlePos(L, b, hx, hy);
            const bool sel = b == selected;
            const float r = 6.5f;
            const Color ring = x.on ? c_curve : Color::lerp(c_bg, c_text, 0.55f);
            if (b == hover) {
                g.setColor(c_hl);
                g.strokeEllipse(hx - r - 2.5f, hy - r - 2.5f, 2.0f * r + 5.0f, 2.0f * r + 5.0f, 1.2f);
            }
            g.setColor(sel && x.on ? c_curve : c_bg);
            g.fillEllipse(hx - r, hy - r, 2.0f * r, 2.0f * r);
            g.setColor(sel && !x.on ? c_hl : ring);
            g.strokeEllipse(hx - r, hy - r, 2.0f * r, 2.0f * r, 1.3f);
            const std::string n = std::to_string(b);
            const float tw = textWidth(n, 7.5f);
            g.setColor(sel && x.on ? c_node_ink : (x.on ? c_text : ring));
            drawTextCY(g, n, hx - tw * 0.5f, hy, tw + 4.0f, 7.5f);
            const bool shown = drag == Drag::Node || drag == Drag::NodeQ || drag == Drag::EdgeLo || drag == Drag::EdgeHi || drag == Drag::Window;
            if (sel && shown && b < static_cast<int>(handle_t.size())) {
                char s[64];
                std::snprintf(s, sizeof s, "%s Hz, %s, Q %.2g", fmtF(x.freq).c_str(), fmtT(handle_t[static_cast<size_t>(b)]).c_str(), static_cast<double>(x.q));
                const float sw = textWidth(s, 8.5f);
                const float tx = std::clamp(hx - sw * 0.5f, L.px + 2.0f, L.px + L.pw - sw - 4.0f);
                const float ty = hy - 20.0f < L.py ? hy + 17.0f : hy - 17.0f;
                g.setColor(c_header.withAlpha(0.92f));
                g.fillRoundedRect(tx - 3.0f, ty - 7.0f, sw + 8.0f, 14.0f, 3.0f);
                g.setColor(c_text);
                drawTextCY(g, s, tx, ty, sw + 4.0f, 8.5f);
            }
        }
    }

    // a small snowflake (three crossing lines)
    void drawFlake(gramsci::Graphics& g, float cx, float cy, float r, const Color& col) const {
        g.setColor(col);
        for (int k = 0; k < 3; ++k) {
            const float a = 3.14159265f * static_cast<float>(k) / 3.0f + 1.5707963f;
            g.drawLine(cx - r * std::cos(a), cy - r * std::sin(a), cx + r * std::cos(a), cy + r * std::sin(a), 1.3f);
        }
    }

    // a value field as in gr.bus~: the label dim, the value lit like a LED (brighter while it is dragged)
    void led(gramsci::Graphics& g, const char* label, const std::string& value, const Slot& s, float cy, float fs,
             bool active, bool lit = true) const {
        const float lw = textWidth(label, fs), vw = textWidth(value, fs);
        const float x0 = s.x + std::max(2.0f, (s.w - lw - 4.0f - vw) * 0.5f);
        g.setColor(c_bar_ink.withAlpha(0.65f));
        drawTextCY(g, label, x0, cy, lw + 4.0f, fs);
        g.setColor(lit ? c_hl.withAlpha(active ? 1.0f : 0.88f) : c_bar_ink.withAlpha(0.45f));
        drawTextCY(g, value, x0 + lw + 4.0f, cy, vw + 4.0f, fs);
    }

    void drawBars(gramsci::Graphics& g, const Lay& L) const {
        const float W = static_cast<float>(width());
        const float top = L.bandH > 0.0f ? L.bandY : L.barY;
        g.setColor(c_bar);
        g.fillRoundedRect(1.0f, top, W - 2.0f, L.barY + L.barH - top, 5.0f);
        const Color ink = c_bar_ink;
        const float fs = 8.0f;
        if (L.bandH > 0.0f) {
            g.setColor(c_border.withAlpha(0.35f));
            g.drawLine(6.0f, L.barY, W - 6.0f, L.barY, 1.0f);
            const fdn::Band& b = current();
            const float cy = L.bandY + L.bandH * 0.5f;
            auto icon = [&](const char* name, const Slot& s, float size, const Color& col) {
                g.setColor(col);
                g.drawLucideIcon(name, s.x + (s.w - size) * 0.5f, cy - size * 0.5f, size, 1.4f, false);
            };
            auto centered = [&](const std::string& t, const Slot& s, const Color& col) {
                const float tw = textWidth(t, fs);
                g.setColor(col);
                drawTextCY(g, t, s.x + (s.w - tw) * 0.5f, cy, tw + 4.0f, fs);
            };
            for (const auto& s : bandSlots()) {
                char t[32];
                switch (s.id) {
                    case Item::BandPrev:
                    case Item::TypePrev: icon("chevron-left", s, 11.0f, ink.withAlpha(0.85f)); break;
                    case Item::BandNext:
                    case Item::TypeNext: icon("chevron-right", s, 11.0f, ink.withAlpha(0.85f)); break;
                    case Item::None: centered(std::to_string(selected) + "/" + std::to_string(P.nbands), s, c_hl); break;
                    case Item::Power: icon("power", s, 12.0f, b.on ? c_on : ink.withAlpha(0.35f)); break;
                    case Item::TypeName: centered(kTypeNames[b.type], s, b.on ? ink : ink.withAlpha(0.45f)); break;
                    case Item::Freq: led(g, "F", fmtF(b.freq), s, cy, fs, drag == Drag::Freq, b.on); break;
                    case Item::Mul:
                        std::snprintf(t, sizeof t, "x%.2f", static_cast<double>(b.mul));
                        led(g, "T", t, s, cy, fs, drag == Drag::Mul, b.on);
                        break;
                    case Item::Q:
                        std::snprintf(t, sizeof t, b.q < 10.0f ? "%.2f" : "%.1f", static_cast<double>(b.q));
                        led(g, "Q", t, s, cy, fs, drag == Drag::Q, b.on);
                        break;
                    case Item::Add: icon("plus", s, 13.0f, ink.withAlpha(P.nbands < fdn::kMaxBands ? 0.85f : 0.3f)); break;
                    case Item::Remove: icon("trash-2", s, 12.0f, ink.withAlpha(P.nbands > 1 ? 0.85f : 0.3f)); break;
                    default: break;
                }
            }
        }
        const float cy = L.barY + L.barH * 0.5f;
        for (const auto& s : barSlots()) {
            char t[32];
            switch (s.id) {
                case Item::Freeze: {
                    const Color col = P.freeze ? c_hl : ink.withAlpha(0.75f);
                    drawFlake(g, s.x + 10.0f, cy, 5.0f, col);
                    g.setColor(col);
                    drawTextCY(g, "Freeze", s.x + 19.0f, cy, s.w - 20.0f, 8.5f);
                    break;
                }
                case Item::Mix:
                    std::snprintf(t, sizeof t, "%.0f%%", static_cast<double>(P.mix) * 100.0);
                    led(g, "Mix", t, s, cy, 8.5f, drag == Drag::Mix);
                    break;
                case Item::Size:
                    std::snprintf(t, sizeof t, "%.2f", static_cast<double>(P.roomSize));
                    led(g, "Size", t, s, cy, 8.5f, drag == Drag::Size);
                    break;
                case Item::T60: led(g, "T60", fmtT(P.t60), s, cy, 8.5f, drag == Drag::T60 || drag == Drag::Relative); break;
                default: break;
            }
        }
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const Lay L = lay();
        g.setColor(c_bg);
        g.fillRoundedRect(0.0f, 0.0f, W, H, 6.0f);
        if (!isPlugDataBackend()) {
            g.setColor(c_border);
            g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
        }
        if (!expanded) {
            if (L.headerH > 0.0f) drawHeader(g, L);
            return;
        }
        drawGrid(g, L);
        drawSelection(g, L);

        // the T60 of the mid band, which the whole curve follows
        const float ty = py(L, P.t60);
        g.setColor(c_text.withAlpha(0.35f));
        for (float x = L.px; x < L.px + L.pw; x += 8.0f) g.drawLine(x, ty, std::min(x + 4.0f, L.px + L.pw), ty, 1.0f);

        if (!curve.empty()) {
            gramsci::Path fill;
            fill.moveTo(L.px, L.py + L.ph);
            gramsci::Path line;
            bool first = true;
            for (const auto& pt : curve) {
                const float x = px(L, pt.first);
                const float y = std::clamp(py(L, pt.second), L.py, L.py + L.ph);
                fill.lineTo(x, y);
                if (first) { line.moveTo(x, y); first = false; } else line.lineTo(x, y);
            }
            fill.lineTo(L.px + L.pw, L.py + L.ph);
            fill.close();
            g.setColor((P.freeze ? c_text : c_curve).withAlpha(P.freeze ? 0.08f : 0.18f));
            g.fillPath(fill);
            g.setColor(P.freeze ? c_text.withAlpha(0.6f) : c_curve);
            g.strokePath(line, 1.6f);
        }
        drawLevelLabels(g, L);
        drawNodes(g, L);
        if (L.headerH > 0.0f) drawHeader(g, L);
        if (L.barH > 0.0f) drawBars(g, L);
        if (menu.open) ob::drawMenu(*this, g, W, H, L.headerH, ob::selectedCode(ord, P.amb == 0), menu.hover, true, badgeColors());
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        const Lay L = lay();
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const bool shift = (mods & 1) != 0;
        const bool alt = (mods & (isPlugDataBackend() ? 4 : 2)) != 0;
        const auto now = std::chrono::steady_clock::now();
        const bool dbl = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click).count() < 350 &&
                         std::abs(x - last_click_x) < 5.0f && std::abs(y - last_click_y) < 5.0f;
        last_click = dbl ? std::chrono::steady_clock::time_point{} : now;
        last_click_x = x;
        last_click_y = y;
        press_x = x;
        press_y = y;
        drag = Drag::None;
        drag_factor = shift ? 0.2f : 1.0f;

        // the order menu takes the click that follows its opening
        if (menu.open) {
            const int code = ob::cellAt(W, H, L.headerH, true, x, y);
            menu = {};
            if (code != ob::kNone) chooseFromMenu(code);
            repaint(gramsci::LAYER_ALL);
            return;
        }
        if (L.headerH > 0.0f && y <= L.headerH) {
            if (!expanded || x >= W - 20.0f) {
                setExpanded(!expanded);
            } else if (ob::badgeBox(*this, W - 22.0f, L.headerH, badgeText()).contains(x, y)) {
                menu.open = true;
                repaint(gramsci::LAYER_ALL);
            }
            return;
        }
        if (L.barH > 0.0f && y >= L.barY) { pressBar(x, dbl); return; }
        if (L.bandH > 0.0f && y >= L.bandY) { pressBand(x, dbl); return; }

        const int h = handleAt(L, x, y);
        if (h >= 0) {
            if (alt) { removeBand(h); return; }
            select(h);
            if (dbl) {
                current().on = !current().on;
                bandChanged(true);
                return;
            }
            beginBandDrag(shift ? Drag::NodeQ : Drag::Node);
            drag_factor = 1.0f;
            return;
        }
        if (const int e = hitEdge(L, x, y)) { beginBandDrag(e == 1 ? Drag::EdgeLo : Drag::EdgeHi); return; }
        if (shift && insideWidth(L, selected, x)) { beginBandDrag(Drag::Window); drag_factor = 1.0f; return; }
        if (dbl) {
            fdn::Band b;
            b.type = fdn::Peak;
            b.freq = clampf(xToF(L, x), kFMin, kFMax);
            b.mul = clampf(yToT(L, y) / P.t60, kMulMin, kMulMax);
            b.q = 4.0f;
            addBand(b);
            return;
        }
        if (!insideWidth(L, selected, x)) {
            const int other = bandAtX(L, x);
            if (other >= 0) select(other);
        }
        drag = Drag::Relative;
        start_a = P.t60;
        repaint(gramsci::LAYER_ALL);
    }

    void beginBandDrag(Drag d) {
        drag = d;
        drag_band = current();
        drag_t = selected < static_cast<int>(handle_t.size()) ? handle_t[static_cast<size_t>(selected)] : P.t60;
        repaint(gramsci::LAYER_ALL);
    }

    void pressBand(float x, bool dbl) {
        Item item = Item::None;
        for (const auto& s : bandSlots())
            if (x >= s.x - 2.0f && x <= s.x + s.w + 1.0f && s.id != Item::None) item = s.id;
        fdn::Band& b = current();
        auto cycle = [&](int step) {
            b.type = (b.type + step + 3) % 3;
            b.q = clampf(b.type == fdn::Peak ? std::max(b.q, 2.0f) : std::min(b.q, 0.707f), 0.1f, fdn::maxQ(b.type));
            bandChanged(true);
        };
        switch (item) {
            case Item::BandPrev: select((selected + P.nbands - 1) % P.nbands); break;
            case Item::BandNext: select((selected + 1) % P.nbands); break;
            case Item::Power: b.on = !b.on; bandChanged(true); break;
            case Item::TypePrev: cycle(-1); break;
            case Item::TypeName:
            case Item::TypeNext: cycle(1); break;
            case Item::Freq: beginBandDrag(Drag::Freq); break;
            case Item::Mul:
                if (dbl) { b.mul = 1.0f; bandChanged(true); } else beginBandDrag(Drag::Mul);
                break;
            case Item::Q:
                if (dbl) { b.q = b.type == fdn::Peak ? 4.0f : 0.5f; bandChanged(true); } else beginBandDrag(Drag::Q);
                break;
            case Item::Add: {
                fdn::Band nb;
                nb.freq = clampf(b.freq * 2.0f, kFMin, kFMax);
                nb.q = 4.0f;
                addBand(nb);
                break;
            }
            case Item::Remove: removeBand(selected); break;
            default: break;
        }
    }

    void pressBar(float x, bool dbl) {
        Item item = Item::None;
        for (const auto& s : barSlots())
            if (x >= s.x - 3.0f && x <= s.x + s.w + 3.0f) item = s.id;
        switch (item) {
            case Item::Freeze: setFreeze(!P.freeze); break;
            case Item::Mix:
                if (dbl) { P.mix = kDefMix; changedAll({"mix"}); } else { drag = Drag::Mix; start_a = P.mix; }
                break;
            case Item::Size:
                if (dbl) { P.roomSize = kDefSize; changedAll({"size"}); } else { drag = Drag::Size; start_a = P.roomSize; }
                break;
            case Item::T60:
                if (dbl) { P.t60 = kDefT60; changedAll({"t60"}); } else { drag = Drag::T60; start_a = P.t60; }
                break;
            default: break;
        }
        repaint(gramsci::LAYER_ALL);
    }

    void mouseDragged(float x, float y, float, float, int) {
        if (drag == Drag::None) return;
        const Lay L = lay();
        const float ox = (x - press_x) * drag_factor, oy = (y - press_y) * drag_factor;
        fdn::Band& b = current();
        const fdn::Band& s = drag_band;
        switch (drag) {
            case Drag::Node: {
                b.freq = clampf(xToF(L, px(L, s.freq) + ox), kFMin, kFMax);
                // the handle follows the mouse: the multiplier changes by the ratio of the T60 under it
                const float t = yToT(L, py(L, drag_t) + oy);
                b.mul = clampf(s.mul * t / std::max(0.01f, drag_t), kMulMin, kMulMax);
                bandChanged(false);
                break;
            }
            case Drag::NodeQ:
            case Drag::Q:
                b.q = clampf(s.q * std::exp(((drag == Drag::Q ? ox : 0.0f) - oy) * 0.015f), 0.1f, fdn::maxQ(b.type));
                bandChanged(false);
                break;
            case Drag::EdgeLo:
            case Drag::EdgeHi: {
                // one edge follows the mouse, the other stays where it was
                const float half = std::pow(2.0f, qToOctaves(s.q) * 0.5f);
                const float lo0 = s.freq / half, hi0 = s.freq * half;
                const float f = clampf(xToF(L, x), kFMin, kFMax);
                float lo = drag == Drag::EdgeLo ? f : lo0, hi = drag == Drag::EdgeHi ? f : hi0;
                if (hi < lo) std::swap(lo, hi);
                b.freq = clampf(std::sqrt(lo * hi), kFMin, kFMax);
                b.q = clampf(octavesToQ(std::max(0.015f, std::log2(hi / lo))), 0.1f, fdn::maxQ(b.type));
                bandChanged(false);
                break;
            }
            case Drag::Window:
                b.freq = clampf(xToF(L, px(L, s.freq) + ox), kFMin, kFMax);
                bandChanged(false);
                break;
            case Drag::Freq:
                b.freq = clampf(s.freq * std::pow(2.0f, (ox - oy) * 0.015f), kFMin, kFMax);
                bandChanged(false);
                break;
            case Drag::Mul:
                b.mul = clampf(s.mul * std::exp((ox - oy) * 0.012f), kMulMin, kMulMax);
                bandChanged(false);
                break;
            case Drag::Relative:
                P.t60 = clampf(start_a * std::exp(-oy * 0.012f), 0.05f, kTMax);
                changedAll({"t60"}, false);
                break;
            case Drag::Mix:
                P.mix = clampf(start_a + (ox - oy) * 0.006f, 0.0f, 1.0f);
                changedAll({"mix"}, false);
                break;
            case Drag::Size:
                P.roomSize = clampf(start_a * std::exp((ox - oy) * 0.01f), fdn::kMinRoomSize, fdn::kMaxRoomSize);
                changedAll({"size"}, false);
                break;
            case Drag::T60:
                P.t60 = clampf(start_a * std::exp((ox - oy) * 0.012f), 0.05f, kTMax);
                changedAll({"t60"}, false);
                break;
            case Drag::None: break;
        }
    }

    void mouseReleased(float, float, int) {
        if (drag == Drag::None) return;
        const Drag d = drag;
        drag = Drag::None;
        switch (d) {
            case Drag::Relative:
            case Drag::T60: changedAll({"t60"}); break;
            case Drag::Mix: changedAll({"mix"}); break;
            case Drag::Size: changedAll({"size"}); break;
            default: bandChanged(true); break;
        }
    }

    void mouseMoved(float x, float y, int) {
        const Lay L = lay();
        if (menu.open) {
            const int c = ob::cellAt(static_cast<float>(width()), static_cast<float>(height()), L.headerH, true, x, y);
            if (c != menu.hover) {
                menu.hover = c;
                repaint(gramsci::LAYER_MAIN);
            }
            return;
        }
        const bool out = y < L.py || y > L.py + L.ph;
        int h = out ? -1 : handleAt(L, x, y);
        const int e = out || h >= 0 ? 0 : hitEdge(L, x, y);
        // over the bandwidth of another band: its handle lights (a click selects it)
        if (h < 0 && e == 0 && !out && !insideWidth(L, selected, x)) h = bandAtX(L, x);
        if (h != hover || e != hover_edge) {
            hover = h;
            hover_edge = e;
            repaint(gramsci::LAYER_MAIN);
        }
    }

    void onResized(int, int h) {
        if (expanded && h >= 80) expanded_h = h;
        repaint(gramsci::LAYER_ALL);
    }

    // ---------------------------------------------------------------- changes
    void ctlReport(const char* selector, float v) {
        if (restoringState()) return;
        t_atom a;
        SETFLOAT(&a, v);
        outletAnything(hdr.sigoutlets, gensym(selector), 1, &a);
    }

    float valueOf(const std::string& s) const {
        if (s == "t60") return P.t60;
        if (s == "mix") return P.mix;
        if (s == "size") return P.roomSize;
        return 0.0f;
    }

    // after a change: curve, DSP and, when it ends, the values at the outlet
    void changedAll(std::initializer_list<const char*> names, bool report = true) {
        updateCurve();
        publish();
        repaint(gramsci::LAYER_ALL);
        if (report)
            for (const char* n : names) ctlReport(n, valueOf(n));
    }

    void emitBand(int i) {
        if (restoringState() || i < 0 || i >= P.nbands) return;
        const fdn::Band& b = P.band[i];
        t_atom a[6];
        SETFLOAT(&a[0], static_cast<float>(i));
        SETSYMBOL(&a[1], gensym(kTypeNames[b.type]));
        SETFLOAT(&a[2], b.freq);
        SETFLOAT(&a[3], b.mul);
        SETFLOAT(&a[4], b.q);
        SETSYMBOL(&a[5], gensym(b.on ? "on" : "off"));
        outletAnything(hdr.sigoutlets, gensym("band"), 6, a);
    }

    void emitSelect() {
        if (restoringState()) return;
        t_atom a;
        SETFLOAT(&a, static_cast<float>(selected));
        outletAnything(hdr.sigoutlets, gensym("select"), 1, &a);
    }

    void bandChanged(bool report) {
        current() = clamped(current());
        updateCurve();
        publish();
        repaint(gramsci::LAYER_ALL);
        if (report) emitBand(selected);
    }

    void listChanged() {
        selected = std::clamp(selected, 0, P.nbands - 1);
        updateCurve();
        publish();
        repaint(gramsci::LAYER_ALL);
        if (restoringState()) return;
        t_atom a;
        SETFLOAT(&a, static_cast<float>(P.nbands));
        outletAnything(hdr.sigoutlets, gensym("bands"), 1, &a);
        for (int i = 0; i < P.nbands; ++i) emitBand(i);
        emitSelect();
    }

    void select(int i) {
        i = std::clamp(i, 0, P.nbands - 1);
        if (i == selected) return;
        selected = i;
        repaint(gramsci::LAYER_ALL);
        emitSelect();
    }

    void addBand(const fdn::Band& b) {
        if (P.nbands >= fdn::kMaxBands) {
            pd_error(&hdr.pd, "[%s] at most %d bands", kName, fdn::kMaxBands);
            return;
        }
        P.band[P.nbands++] = clamped(b);
        selected = P.nbands - 1;
        listChanged();
    }

    void removeBand(int i) {
        if (P.nbands <= 1 || i < 0 || i >= P.nbands) return;
        for (int k = i; k < P.nbands - 1; ++k) P.band[k] = P.band[k + 1];
        --P.nbands;
        if (selected >= i && selected > 0) --selected;
        listChanged();
    }

    void setFreeze(bool on) {
        if (on == P.freeze) return;
        P.freeze = on;
        publish();
        repaint(gramsci::LAYER_ALL);
        ctlReport("freeze", on ? 1.0f : 0.0f);
    }

    // the channels follow the settings (the outlet changes its number of channels with the graph)
    void updateGraph() {
        if (nsig <= 0) return;                      // no DSP yet
        const int in = wantedInputs(nsig);
        if (in != nin || (outs > 0 ? outs : in) != nout) canvas_update_dsp();
    }

    // a choice in the order menu: a change made by hand, kept with the patch
    void chooseFromMenu(int code) {
        if (code == ob::kPlain) {
            if (P.amb == 0) return;
            P.amb = 0;
        } else {
            if (P.amb == 0) P.amb = 1;              // an order means Ambisonics: sn3d unless chosen otherwise
            ord = code == ob::kAuto ? -1 : code;
        }
        orderChanged();
        if (hdr.canvas) canvas_dirty(hdr.canvas, 1);
    }

    void orderChanged() {
        changedAll({});
        updateGraph();
        if (restoringState()) return;
        t_atom a;
        if (ord < 0) SETSYMBOL(&a, gensym("auto"));
        else SETFLOAT(&a, static_cast<float>(ord));
        outletAnything(hdr.sigoutlets, gensym("ord"), 1, &a);
        SETSYMBOL(&a, gensym(normName(P.amb)));
        outletAnything(hdr.sigoutlets, gensym("norm"), 1, &a);
    }

    static const char* normName(int amb) {
        return amb == 1 ? "sn3d" : amb == 2 ? "n3d" : amb == 3 ? "maxn" : "none";
    }

    // --------------------------------------------------------------- messages
    void onBang(int) { emitState(); }

    void onFloat(int, float f) { setParam("mix", 1, floatAtom(f)); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "clear" || sel == "reset") {
            clear_req.store(true);
        } else if (sel == "t60at") {
            const float f = (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : 1000.0f;
            t_atom a[2];
            SETFLOAT(&a[0], f);
            SETFLOAT(&a[1], static_cast<float>(fdn::t60At(P, static_cast<double>(sr), static_cast<double>(clampf(f, 1.0f, 0.49f * sr)), lines())));
            outletAnything(hdr.sigoutlets, gensym("t60at"), 2, a);
        } else if (!setParam(sel, argc, argv)) {
            pd_error(&hdr.pd, "[%s] unknown message: %s", kName, sel.c_str());
        }
    }

    static std::vector<gramsci::AtomValue> values(int argc, t_atom* argv) {
        std::vector<gramsci::AtomValue> v;
        for (int i = 0; i < argc; ++i) v.push_back(gramsci::AtomValue::fromAtom(argv[i]));
        return v;
    }

    // Shared by messages, attributes' restore and the properties panel
    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        auto sym = [&](int i) { return (argc > i && argv[i].a_type == A_SYMBOL) ? std::string(atom_getsymbol(&argv[i])->s_name) : std::string(); };
        if (sel == "t60") { P.t60 = clampf(num(kDefT60), 0.05f, kTMax); changedAll({"t60"}); return true; }
        // bands
        if (sel == "band" && argc >= 2) {               // band <i> <type> [Hz [mul [q]]] [on|off]
            const int i = static_cast<int>(num(0.0f));
            if (i < 0 || i > P.nbands || i >= fdn::kMaxBands) { pd_error(&hdr.pd, "[%s] band %d: no such band", kName, i); return true; }
            std::vector<fdn::Band> parsed;
            if (!parseBands(values(argc - 1, argv + 1), parsed)) return true;
            if (i == P.nbands) ++P.nbands;
            P.band[i] = parsed[0];
            selected = i;
            listChanged();
            return true;
        }
        if (sel == "bands" || sel == "bandspec") {     // the whole list
            if (sel == "bands" && (argc == 0 || argv[0].a_type == A_FLOAT)) return true;   // "bands <n>" is output only
            std::vector<fdn::Band> parsed;
            if (parseBands(values(argc, argv), parsed)) {
                setBands(parsed);
                declared_spec = specText();
                listChanged();
            }
            return true;
        }
        if (sel == "add") {
            fdn::Band b;
            b.freq = 1000.0f;
            b.q = 4.0f;
            if (argc > 0) {
                std::vector<fdn::Band> parsed;
                if (!parseBands(values(argc, argv), parsed)) return true;
                b = parsed[0];
            }
            addBand(b);
            return true;
        }
        if (sel == "remove") { removeBand(argc > 0 ? static_cast<int>(num(0.0f)) : selected); return true; }
        if (sel == "select" || sel == "selectband") { select(static_cast<int>(num(0.0f))); return true; }
        if (sel == "type") {
            int t = current().type;
            if (parseType(sym(0), t)) { current().type = t; bandChanged(true); }
            else pd_error(&hdr.pd, "[%s] type lowshelf|peak|highshelf", kName);
            return true;
        }
        if (sel == "freq") { current().freq = num(current().freq); bandChanged(true); return true; }
        if (sel == "mul") { current().mul = num(current().mul); bandChanged(true); return true; }
        if (sel == "q") { current().q = num(current().q); bandChanged(true); return true; }
        if (sel == "on") { current().on = num(1.0f) != 0.0f; bandChanged(true); return true; }
        if (sel == "lowfreq") { shelf(fdn::LowShelf).freq = clampf(num(100.0f), kFMin, kFMax); listChanged(); return true; }
        if (sel == "lowmul") { shelf(fdn::LowShelf).mul = clampf(num(1.0f), kMulMin, kMulMax); listChanged(); return true; }
        if (sel == "highfreq") { shelf(fdn::HighShelf).freq = clampf(num(2000.0f), kFMin, kFMax); listChanged(); return true; }
        if (sel == "highmul") { shelf(fdn::HighShelf).mul = clampf(num(0.5f), kMulMin, kMulMax); listChanged(); return true; }
        // loop filter, network, output
        if (sel == "hporder" || sel == "hpslope") {
            if (argc > 0 && argv[0].a_type == A_FLOAT && sel == "hpslope") P.hpOrder = hpIndex(std::to_string(static_cast<int>(num(0.0f))));
            else if (argc > 0 && argv[0].a_type == A_SYMBOL) P.hpOrder = hpIndex(atom_getsymbol(argv)->s_name);
            else P.hpOrder = std::clamp(static_cast<int>(num(0.0f)), 0, 3);
            changedAll({});
            return true;
        }
        if (sel == "hpfreq") { P.hpFreq = clampf(num(20.0f), kFMin, 2000.0f); changedAll({}); return true; }
        if (sel == "hpq") { P.hpQ = clampf(num(0.7f), 0.1f, 0.9f); changedAll({}); return true; }
        if (sel == "size") {
            P.roomSize = clampf(num(kDefSize), fdn::kMinRoomSize, fdn::kMaxRoomSize);
            changedAll({"size"});
            return true;
        }
        if (sel == "linesindex") { const int i = std::clamp(static_cast<int>(num(5.0f)), 0, 7); P.lines = i == 0 ? 0 : 2 << i; changedAll({}); return true; }
        if (sel == "lines") { P.lines = linesValue(num(64.0f)); changedAll({}); return true; }
        if (sel == "moddepth") { P.modDepth = clampf(num(0.0f), 0.0f, fdn::kMaxModMs); changedAll({}); return true; }
        if (sel == "modrate") { P.modRate = clampf(num(0.5f), 0.05f, 10.0f); changedAll({}); return true; }
        if (sel == "mix" || sel == "wet") { P.mix = clampf(num(kDefMix), 0.0f, 1.0f); changedAll({"mix"}); return true; }
        if (sel == "gain") { P.gain = clampf(num(1.0f), 0.0f, 16.0f); publish(); return true; }
        if (sel == "fadein") { P.fadeIn = clampf(num(0.1f), 0.0f, 1.0f); publish(); return true; }
        if (sel == "freeze") { setFreeze(num(1.0f) != 0.0f); return true; }
        if (sel == "outs") {
            outs = std::clamp(static_cast<int>(num(0.0f)), 0, fdn::kMaxChannels);
            changedAll({});
            updateGraph();
            return true;
        }
        if (sel == "norm") {
            P.amb = gramsci::choiceIndex(argc, argv, {"none", "sn3d", "n3d", "maxn"}, 0);
            orderChanged();
            return true;
        }
        if (sel == "ord" || sel == "order") {
            if (sym(0) == "auto") ord = -1;
            else if (argc > 0 && argv[0].a_type == A_FLOAT) ord = std::clamp(static_cast<int>(num(3.0f)), 0, gramsci::amb::kMaxOrder);
            else { pd_error(&hdr.pd, "[%s] ord <auto|0..8>", kName); return true; }
            orderChanged();
            return true;
        }
        if (sel == "ordindex") {                    // properties: 0 = auto, then the orders
            ord = std::clamp(static_cast<int>(num(0.0f)), 0, gramsci::amb::kMaxOrder + 1) - 1;
            orderChanged();
            return true;
        }
        if (sel == "guifps" || sel == "fps") { if (num(0.0f) > 0) setGuiFps(std::clamp(num(20.0f), 1.0f, 120.0f)); return true; }
        if (nodeGainAny(sel, argc, argv)) return true;
        return false;
    }

    void declareProperties(PropertyBuilder& b) {
        if (!b.state) declared_spec = specText();
        b.section("Reverb");
        b.addFloat("Dry/wet mix", "mix", P.mix, 0.0f, 1.0f);
        b.addFloat("Room size", "size", P.roomSize, fdn::kMinRoomSize, fdn::kMaxRoomSize);
        b.addFloat("T60 (s)", "t60", P.t60, 0.05f, kTMax);
        b.addBool("Freeze", "freeze", P.freeze);
        b.addFloat("Tail gain", "gain", P.gain, 0.0f, 16.0f);
        b.addFloat("Fade-in", "fadein", P.fadeIn, 0.0f, 1.0f);

        b.section("Decay bands");
        b.addText("Bands (type freq T60-factor q)", "bandspec", declared_spec.c_str());
        b.addInt("Selected band", "selectband", selected, 0, fdn::kMaxBands - 1);
        b.addCombo("High pass in the loop", "hporder", P.hpOrder, {"off", "6 dB/oct", "12 dB/oct", "24 dB/oct"});
        b.addFloat("High pass frequency (Hz)", "hpfreq", P.hpFreq, kFMin, 2000.0f);
        b.addFloat("High pass Q", "hpq", P.hpQ, 0.1f, 0.9f);

        b.section("Network");
        b.addCombo("Lines", "linesindex", P.lines == 0 ? 0 : std::clamp(linesLog2(P.lines) - 1, 1, 7),
                   {"auto", "4", "8", "16", "32", "64", "128", "256"});
        b.addFloat("Modulation depth (ms)", "moddepth", P.modDepth, 0.0f, fdn::kMaxModMs);
        b.addFloat("Modulation rate (Hz)", "modrate", P.modRate, 0.05f, 10.0f);
        if (!b.state) declared_nodes = nodeText(true);
        b.addText("Node gains (dB per line; empty = equal)", "nodes", declared_nodes.c_str());

        b.section("Channels");
        b.addCombo("Ambisonics normalization (none = plain multichannel)", "norm", P.amb, {"none", "sn3d", "n3d", "maxn"});
        b.addCombo("Ambisonics order", "ordindex", ord + 1, {"auto (follow input)", "0", "1", "2", "3", "4", "5", "6", "7", "8"});
        b.addInt("Output channels (0 = as inputs)", "outs", outs, 0, fdn::kMaxChannels);

        b.section("View");
        b.addFloat("Frames per second", "guifps", guiFps(), 1.0f, 120.0f);

        b.section("Appearance");
        themeProperty(b);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        if (std::strcmp(method, "bandspec") == 0 && gramsci::atomsToText(argc, argv) == declared_spec) return;
        if (std::strcmp(method, "nodes") == 0) {                 // the field is a dB list
            if (gramsci::atomsToText(argc, argv) == declared_nodes) return;
            if (nodeGainParse(values(argc, argv), true)) nodeGainChanged();
            return;
        }
        setParam(method, argc, argv);
    }

    // ------------------------------------------------------------------ presets
    void savePreset(StateWriter& w) {
        w.msg("t60", {P.t60});
        Atoms a;
        for (int i = 0; i < P.nbands; ++i) {
            const fdn::Band& b = P.band[i];
            a.s(kTypeNames[b.type]).f(b.freq).f(b.mul).f(b.q);
            if (!b.on) a.s("off");
        }
        w.msg("bands", a);
        w.msg("select", {static_cast<float>(selected)});
        w.msg("hporder", {static_cast<float>(P.hpOrder)});
        w.msg("hpfreq", {P.hpFreq});
        w.msg("size", {P.roomSize});
        w.msg("lines", {static_cast<float>(P.lines)});
        w.msg("moddepth", {P.modDepth});
        w.msg("modrate", {P.modRate});
        if (!P.nodeGain.empty()) {
            Atoms na;
            for (float g : P.nodeGain) na.f(g);
            w.msg("nodes", na);
        }
        w.msg("gain", {P.gain});
        w.msg("fadein", {P.fadeIn});
        w.msg("mix", {P.mix});
        w.msg("freeze", {P.freeze ? 1.0f : 0.0f});
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s, argc, argv); }
    void presetOutput() { emitState(); }

    // order and normalization chosen after creation: they decide the channels, so they always go with the patch
    void saveLayout(StateWriter& w) {
        if (P.amb != amb_args && !this->panelTouched("norm")) w.msg("norm", Atoms().s(normName(P.amb)));
        if (ord != ord_args) w.msg("ord", ord < 0 ? Atoms().s("auto") : Atoms{static_cast<float>(ord)});
        if (!P.nodeGain.empty()) {          // per-node gains are user data: kept even without "keep"
            Atoms a;
            for (float g : P.nodeGain) a.f(g);
            w.msg("nodes", a);
        }
    }
    bool savesProperty(const std::string& m) const { return m != "norm" && m != "ordindex" && m != "nodes"; }

private:
    static float clampf(float v, float lo, float hi) {
        if (!(v > lo)) return lo;           // also NaN
        return v > hi ? hi : v;
    }

    static t_atom* floatAtom(float f) {
        static thread_local t_atom a;
        SETFLOAT(&a, f);
        return &a;
    }

    static int hpIndex(const std::string& s) {
        if (s == "6" || s == "1") return 1;
        if (s == "12" || s == "2") return 2;
        if (s == "24" || s == "3") return 3;
        return 0;
    }

    static int linesLog2(int n) {
        int l = 0;
        while ((1 << l) < n) ++l;
        return l;
    }

    // 0 = auto, else the power of two from 4 to 256 nearest to the value
    static int linesValue(float v) {
        if (!(v >= 1.0f)) return 0;
        int s = fdn::kMinSize;
        while (s < fdn::kMaxSize && static_cast<float>(s) * 1.4142f < v) s <<= 1;
        return s;
    }

    void emitOne(const char* selector, float v) {
        t_atom a;
        SETFLOAT(&a, v);
        outletAnything(hdr.sigoutlets, gensym(selector), 1, &a);
    }

    void emitState() {
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<float>(nin));
        SETFLOAT(&a[1], static_cast<float>(nout));
        outletAnything(hdr.sigoutlets, gensym("channels"), 2, a);
        if (ord < 0) SETSYMBOL(&a[0], gensym("auto")); else SETFLOAT(&a[0], static_cast<float>(ord));
        outletAnything(hdr.sigoutlets, gensym("ord"), 1, a);
        SETSYMBOL(&a[0], gensym(normName(P.amb)));
        outletAnything(hdr.sigoutlets, gensym("norm"), 1, a);
        emitOne("lines", static_cast<float>(lines()));
        emitOne("size", P.roomSize);
        emitOne("t60", P.t60);
        emitOne("mix", P.mix);
        emitOne("freeze", P.freeze ? 1.0f : 0.0f);
        emitOne("bands", static_cast<float>(P.nbands));
        for (int i = 0; i < P.nbands; ++i) emitBand(i);
        emitSelect();
    }

    static void onInfoTick(GrFdnReverb* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->reported_in = self->nin;
        self->reported_out = self->nout;
        self->reported_sig = self->nsig;
        t_atom a[2];
        SETFLOAT(&a[0], static_cast<float>(self->nin));
        SETFLOAT(&a[1], static_cast<float>(self->nout));
        self->outletAnything(self->hdr.sigoutlets, gensym("channels"), 2, a);
        if (self->mismatch() && self->nsig > 1) {     // one channel: maybe nothing connected yet
            const int o = self->fixedOrder(), io = ob::orderOf(self->nsig);
            char hint[96] = "";
            if (io >= 0) std::snprintf(hint, sizeof hint, " (the input is order %d: ord %d, or ord auto)", io, io);
            pd_error(&self->hdr.pd, "[%s] the input has %d channels but order %d takes %d: %s%s", kName,
                     self->nsig, o, self->nin, self->nsig > self->nin ? "the extra channels are dropped" : "the missing channels are silent", hint);
        }
        if (self->P.amb > 0 && self->fixedOrder() < 0 && ob::orderOf(self->nout) < 0)
            pd_error(&self->hdr.pd, "[%s] norm %s needs (order + 1)^2 output channels, not %d: the tail is not weighted", kName,
                     normName(self->P.amb), self->nout);
        const int need = std::max(self->nin, self->nout);
        if (self->P.lines > 0 && need > fdn::pow2Size(self->P.lines) && !self->warned_fold) {
            self->warned_fold = true;
            pd_error(&self->hdr.pd, "[%s] %d channels on %d lines: the extra channels share lines (use lines >= channels, or lines 0)",
                     kName, need, fdn::pow2Size(self->P.lines));
        }
    }
};

extern "C" void setup_gr0x2eamb0x2efdnreverb_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrFdnReverb::registerClass("gr.amb.fdnreverb~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}

extern "C" void setup_gr0x2eamb0x2efdnreverb0x7e(void) { setup_gr0x2eamb0x2efdnreverb_tilde(); }
