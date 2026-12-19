/**
 * @file pitch_tilde.cpp
 * @brief gr.shift~ and gr.psola~ - pitch shifters (the engines are in core/gr_pitch.h)
 *
 * [gr.shift~ <semitones>]   one multichannel signal in and out, each channel shifted on its own.
 *   @mode delay   granular delay line (lowest latency, a little rough on pure tones)
 *   @mode wsola   time-domain grains aligned by waveform similarity
 *   @mode pv      phase vocoder that moves the spectral peaks (formants can be kept or moved)
 * [gr.psola~ <semitones>]   time-domain pitch-synchronous overlap-add for voices and other monophonic sounds.
 *   The pitch is followed (or given with f0) and the grains are laid out again at another spacing, so the
 *   formants stay where they were (@preserve 1) or follow the pitch (@preserve 0).
 *
 * Messages: <float> (semitones), st <x>, cents <x>, ratio <r>, formant <semitones>, preserve 0|1, mix <0..1>,
 *   glide <ms>, mode <name> (gr.shift~), window <ms>, taps <2|4>, search <ms>, fft <n>, lifter <ms>,
 *   f0 <Hz|0>, minf0 <Hz>, maxf0 <Hz>, target <Hz|0>, threshold <x>, gate <dB>, synth bounded|normalized,
 *   report <ms>, reset, bang (state), theme, dark 0|1.
 * Outlet 1 sends: latency <samples> <ms>, channels <n>, and with gr.psola~ f0 <Hz per channel> (0 = unvoiced).
 * Index numbering starts at 0 (channels).
 */

#include "gramsci.hpp"
#include "gr_pitch.h"

#include <atomic>
#include <cstdio>

namespace pitch = gramsci::pitch;

constexpr int kShift = 0;
constexpr int kPsola = 1;

template <int Kind>
class GrPitch : public gramsci::Object<GrPitch<Kind>> {
public:
    using Base = gramsci::Object<GrPitch<Kind>>;
    using Base::hdr;
    using Base::repaint;
    using Base::stateMutex;
    using Base::width;
    using Base::height;
    using Base::useTheme;
    using Base::guiFps;
    using PropertyBuilder = typename Base::PropertyBuilder;
    using StateWriter = typename Base::StateWriter;
    using Atoms = typename Base::Atoms;

    static constexpr int kMaxChannels = 128;
    static constexpr float kHeight = 26.0f;
    static constexpr const char* kName = Kind == kShift ? "gr.shift~" : "gr.psola~";

    // settings
    float st = 0.0f, cents = 0.0f, formant_st = 0.0f;
    bool preserve = Kind == kPsola;
    float mix = 1.0f, glide = 20.0f, lifter = 1.5f;
    float f0 = 0.0f, target = 0.0f, threshold = 0.2f, gate_db = -60.0f;
    bool bounded = true;
    float report_ms = 0.0f;
    pitch::Config cfg;

    // look
    bool dark = true;
    gramsci::Color c_bg, c_border, c_text, c_dim, c_accent, c_meter, c_clip;

    // DSP
    double sr = 48000.0;
    int block = 64, nch = 0;
    t_sample* in_vec = nullptr;
    t_sample* out_vec = nullptr;
    pitch::Bank* active = nullptr;                    // used by the audio thread only
    std::atomic<pitch::Bank*> pending{nullptr};       // built outside the audio thread, taken at the next block
    std::atomic<pitch::Bank*> retired[4] = {{nullptr}, {nullptr}, {nullptr}, {nullptr}};
    std::atomic<float> peak{0.0f};
    std::atomic<int> latency_samples{0};
    float shown_peak = 0.0f;
    bool rebuild_wanted = false;

    t_clock* gui_clock = nullptr;
    t_clock* rebuild_clock = nullptr;
    t_clock* report_clock = nullptr;
    t_clock* info_clock = nullptr;

    // mouse
    float drag_y = 0.0f, drag_st = 0.0f;
    bool dragging = false;

    static constexpr bool followsDefaultTheme() { return true; }

    ~GrPitch() {
        this->stopRenderWorker();
        if (gui_clock) clock_free(gui_clock);
        if (rebuild_clock) clock_free(rebuild_clock);
        if (report_clock) clock_free(report_clock);
        if (info_clock) clock_free(info_clock);
        delete pending.exchange(nullptr);
        for (auto& r : retired) delete r.exchange(nullptr);
        delete active;
    }

    void onTheme(const gramsci::theme::Theme& t) {
        dark = t.dark();
        c_bg = t.well;
        c_border = t.border;
        c_text = t.text;
        c_dim = t.textDim;
        c_accent = t.led;
        c_meter = t.vu;
        c_clip = t.rec;
    }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        cfg.mode = Kind == kPsola ? pitch::Mode::Psola : pitch::Mode::Delay;
        st = std::clamp(p.getPositionalFloat(0, p.getFloat("st semitones", 0.0f)), -48.0f, 48.0f);
        cents = std::clamp(p.getFloat("cents", 0.0f), -100.0f, 100.0f);
        formant_st = std::clamp(p.getFloat("formant", 0.0f), -24.0f, 24.0f);
        preserve = p.getBool("preserve", Kind == kPsola);
        mix = std::clamp(p.getFloat("mix", 1.0f), 0.0f, 1.0f);
        glide = std::clamp(p.getFloat("glide", 20.0f), 0.0f, 5000.0f);
        if (Kind == kShift) {
            const std::string m = p.getString("mode", "delay");
            cfg.mode = m == "wsola" ? pitch::Mode::Wsola : m == "pv" ? pitch::Mode::Pv : pitch::Mode::Delay;
        }
        cfg.window_ms = std::clamp(p.getFloat("window", 30.0f), 5.0f, 200.0f);
        cfg.taps = tapsChoice(p.getFloat("taps", 2.0f));
        cfg.search_ms = std::clamp(p.getFloat("search", 6.0f), 0.5f, 30.0f);
        cfg.fft = fftChoice(p.getFloat("fft", 2048.0f));
        lifter = std::clamp(p.getFloat("lifter", 1.5f), 0.3f, 6.0f);
        f0 = std::clamp(p.getFloat("f0", 0.0f), 0.0f, 4000.0f);
        cfg.minf0 = std::clamp(p.getFloat("minf0", 100.0f), 30.0f, 400.0f);
        cfg.maxf0 = std::clamp(p.getFloat("maxf0", 800.0f), cfg.minf0 + 20.0f, 2000.0f);
        target = std::clamp(p.getFloat("target", 0.0f), 0.0f, 4000.0f);
        threshold = std::clamp(p.getFloat("threshold", 0.2f), 0.05f, 0.6f);
        gate_db = std::clamp(p.getFloat("gate", -60.0f), -120.0f, 0.0f);
        bounded = p.getString("synth", "bounded") != "normalized";
        report_ms = std::clamp(p.getFloat("report", 0.0f), 0.0f, 10000.0f);
        sr = std::max(1.0f, sys_getsr());
        cfg.sr = sr;

        useTheme(p);
        this->createDspOutlets(1, 1);
        hdr.inlets = 1;
        this->setResizable(true, 150, static_cast<int>(kHeight), false);
        this->setSize(std::max(150.0f, p.getFloat("width w", 220.0f)), kHeight);
        this->setGuiFps(20.0f);

        gui_clock = clock_new(this, reinterpret_cast<t_method>(&GrPitch::onGuiTick));
        rebuild_clock = clock_new(this, reinterpret_cast<t_method>(&GrPitch::onRebuildTick));
        report_clock = clock_new(this, reinterpret_cast<t_method>(&GrPitch::onReportTick));
        info_clock = clock_new(this, reinterpret_cast<t_method>(&GrPitch::onInfoTick));
        clock_delay(gui_clock, 50.0);
        if (report_ms > 0.0f) clock_delay(report_clock, report_ms);
    }

    // 1024, 2048 or 4096 as a size, or as the index of the combo of the properties (0..2)
    static int fftChoice(float v) {
        if (v < 8.0f) return v >= 1.5f ? 4096 : v >= 0.5f ? 2048 : 1024;
        return v >= 3000.0f ? 4096 : v >= 1500.0f ? 2048 : 1024;
    }
    // 2 or 4 taps, or the index 0 or 1 of the combo
    static int tapsChoice(float v) { return v >= 3.0f ? 4 : v >= 2.0f ? 2 : v >= 0.5f ? 4 : 2; }

    float ratio() const { return std::exp2((st + cents * 0.01f) / 12.0f); }
    float formantRatio() const { return std::exp2(formant_st / 12.0f); }

    // ------------------------------------------------------------------ DSP
    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(stateMutex());
        const t_signal* in = sp[0];
        const double newsr = sys_getsr() > 0.0f ? sys_getsr() : 48000.0;
        const int n = in->s_n;
        const int ch = std::clamp(in->s_nchans, 1, kMaxChannels);
        const bool changed = !active || newsr != sr || n != block || ch != nch;
        sr = newsr;
        block = n;
        nch = ch;
        in_vec = in->s_vec;
        signal_setmultiout(&sp[1], nch);
        out_vec = sp[1]->s_vec;
        if (changed || rebuild_wanted) rebuild();
        dsp_add(&GrPitch::performCallback, 1, this);
    }

    // new engines, built here and taken by the audio thread at its next block
    void rebuild() {
        rebuild_wanted = false;
        if (nch <= 0) return;
        for (auto& r : retired) delete r.exchange(nullptr);
        delete pending.exchange(nullptr);
        cfg.sr = sr;
        cfg.max_block = block;
        auto* bank = new pitch::Bank(cfg, nch);
        latency_samples.store(bank->latency());
        pending.store(bank);
        clock_delay(info_clock, 0.0);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPitch*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        if (pitch::Bank* fresh = pending.exchange(nullptr)) {
            pitch::Bank* old = active;
            active = fresh;
            if (old) {
                bool kept = false;
                for (auto& r : retired) {
                    pitch::Bank* expected = nullptr;
                    if (r.compare_exchange_strong(expected, old)) { kept = true; break; }
                }
                (void)kept;                    // all four slots taken: not freed here, the object frees at the end
            }
        }
        const int n = block;
        if (!active || active->channels != nch) {
            std::fill(out_vec, out_vec + static_cast<size_t>(n) * static_cast<size_t>(nch), 0.0f);
            return;
        }
        pitch::Params prm = params();
        const float r = ratio();
        const bool unity = std::fabs(r - 1.0f) < 1e-4f && std::fabs(formant_st) < 1e-3f && !(Kind == kPsola && target > 0.0f);
        float pk = 0.0f;
        for (int c = 0; c < nch; ++c) {
            const t_sample* in = in_vec + static_cast<size_t>(c) * static_cast<size_t>(n);
            t_sample* out = out_vec + static_cast<size_t>(c) * static_cast<size_t>(n);
            active->voices[static_cast<size_t>(c)]->process(in, out, n, r, unity, prm);
            for (int i = 0; i < n; ++i) pk = std::max(pk, std::fabs(out[i]));
        }
        if (pk > peak.load(std::memory_order_relaxed)) peak.store(pk, std::memory_order_relaxed);
    }

    pitch::Params params() const {
        pitch::Params p;
        p.formant = formantRatio();
        p.preserve = preserve;
        p.mix = mix;
        p.glide_ms = glide;
        p.lifter_ms = lifter;
        p.f0 = f0;
        p.target = target;
        p.threshold = threshold;
        p.gate_db = gate_db;
        p.bounded = bounded;
        return p;
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) { emitState(); }
    void onFloat(int, float f) { setParam("st", 1, &floatAtom(f)); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "reset") { scheduleRebuild(); return; }
        if (!setParam(sel, argc, argv)) pd_error(&hdr.pd, "[%s] unknown message: %s", kName, sel.c_str());
    }

    t_atom& floatAtom(float f) {
        SETFLOAT(&scratch_atom_, f);
        return scratch_atom_;
    }

    void scheduleRebuild() {
        rebuild_wanted = true;
        if (nch > 0) clock_delay(rebuild_clock, 0.0);
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        auto fin = [](float v, float d) { return std::isfinite(v) ? v : d; };
        if (sel == "st" || sel == "semitones") st = std::clamp(fin(num(0.0f), 0.0f), -48.0f, 48.0f);
        else if (sel == "cents") cents = std::clamp(fin(num(0.0f), 0.0f), -100.0f, 100.0f);
        else if (sel == "ratio") {
            const float r = std::clamp(fin(num(1.0f), 1.0f), 0.0625f, 16.0f);
            st = std::clamp(12.0f * std::log2(r), -48.0f, 48.0f);
            cents = 0.0f;
        }
        else if (sel == "formant") formant_st = std::clamp(fin(num(0.0f), 0.0f), -24.0f, 24.0f);
        else if (sel == "preserve") preserve = num(1.0f) != 0.0f;
        else if (sel == "mix") mix = std::clamp(fin(num(1.0f), 1.0f), 0.0f, 1.0f);
        else if (sel == "glide") glide = std::clamp(fin(num(20.0f), 20.0f), 0.0f, 5000.0f);
        else if (sel == "lifter") lifter = std::clamp(fin(num(1.5f), 1.5f), 0.3f, 6.0f);
        else if (sel == "f0") f0 = std::clamp(fin(num(0.0f), 0.0f), 0.0f, 4000.0f);
        else if (sel == "target") target = std::clamp(fin(num(0.0f), 0.0f), 0.0f, 4000.0f);
        else if (sel == "threshold") threshold = std::clamp(fin(num(0.2f), 0.2f), 0.05f, 0.6f);
        else if (sel == "gate") gate_db = std::clamp(fin(num(-60.0f), -60.0f), -120.0f, 0.0f);
        else if (sel == "synth") bounded = gramsci::choiceIndex(argc, argv, {"bounded", "normalized"}, bounded ? 0 : 1) == 0;
        else if (sel == "report") {
            report_ms = std::clamp(fin(num(0.0f), 0.0f), 0.0f, 10000.0f);
            if (report_clock) { clock_unset(report_clock); if (report_ms > 0.0f) clock_delay(report_clock, report_ms); }
        }
        else if (sel == "mode" && Kind == kShift) {
            const int m = gramsci::choiceIndex(argc, argv, {"delay", "wsola", "pv"}, static_cast<int>(cfg.mode));
            if (static_cast<int>(cfg.mode) != m) { cfg.mode = static_cast<pitch::Mode>(m); scheduleRebuild(); }
        }
        else if (sel == "window") {
            const float v = std::clamp(fin(num(30.0f), 30.0f), 5.0f, 200.0f);
            if (v != cfg.window_ms) { cfg.window_ms = v; scheduleRebuild(); }
        }
        else if (sel == "taps") {
            const int v = tapsChoice(num(2.0f));
            if (v != cfg.taps) { cfg.taps = v; scheduleRebuild(); }
        }
        else if (sel == "search") {
            const float v = std::clamp(fin(num(6.0f), 6.0f), 0.5f, 30.0f);
            if (v != cfg.search_ms) { cfg.search_ms = v; scheduleRebuild(); }
        }
        else if (sel == "fft") {
            const int v = fftChoice(num(2048.0f));
            if (v != cfg.fft) { cfg.fft = v; scheduleRebuild(); }
        }
        else if (sel == "minf0") {
            const float v = std::clamp(fin(num(100.0f), 100.0f), 30.0f, 400.0f);
            if (v != cfg.minf0) { cfg.minf0 = v; cfg.maxf0 = std::max(cfg.maxf0, v + 20.0f); scheduleRebuild(); }
        }
        else if (sel == "maxf0") {
            const float v = std::clamp(fin(num(800.0f), 800.0f), cfg.minf0 + 20.0f, 2000.0f);
            if (v != cfg.maxf0) { cfg.maxf0 = v; scheduleRebuild(); }
        }
        else if (sel == "dark") { dark = num(1.0f) != 0.0f; this->clearThemeName(); }
        else return false;
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("Pitch");
        b.addFloat("Semitones", "st", st, -48.0f, 48.0f);
        b.addFloat("Cents", "cents", cents, -100.0f, 100.0f);
        b.addFloat("Glide (ms)", "glide", glide, 0.0f, 5000.0f);
        b.addFloat("Wet mix", "mix", mix, 0.0f, 1.0f);

        b.section("Formants");
        b.addBool(Kind == kPsola ? "Keep the formants" : "Keep the formants (pv)", "preserve", preserve);
        b.addFloat("Formant shift (semitones)", "formant", formant_st, -24.0f, 24.0f);

        if (Kind == kShift) {
            b.section("Engine");
            b.addCombo("Mode", "mode", static_cast<int>(cfg.mode), {"delay", "wsola", "pv"});
            b.addFloat("Grain (ms, delay and wsola)", "window", cfg.window_ms, 5.0f, 200.0f);
            b.addCombo("Taps (delay)", "taps", cfg.taps == 4 ? 1 : 0, {"2", "4"});
            b.addFloat("Search (ms, wsola)", "search", cfg.search_ms, 0.5f, 30.0f);
            b.addCombo("FFT size (pv)", "fft", cfg.fft == 4096 ? 2 : cfg.fft == 2048 ? 1 : 0, {"1024", "2048", "4096"});
            b.addFloat("Envelope smoothing (ms, pv)", "lifter", lifter, 0.3f, 6.0f);
        } else {
            b.section("Voice");
            b.addFloat("Input f0 (Hz, 0 = detect)", "f0", f0, 0.0f, 4000.0f);
            b.addFloat("Lowest f0 (Hz)", "minf0", cfg.minf0, 30.0f, 400.0f);
            b.addFloat("Highest f0 (Hz)", "maxf0", cfg.maxf0, 50.0f, 2000.0f);
            b.addFloat("Target f0 (Hz, 0 = use the pitch)", "target", target, 0.0f, 4000.0f);
            b.addFloat("Voicing threshold", "threshold", threshold, 0.05f, 0.6f);
            b.addFloat("Gate (dB)", "gate", gate_db, -120.0f, 0.0f);
            b.addCombo("Synthesis", "synth", bounded ? 0 : 1, {"bounded", "normalized"});
            b.addFloat("Envelope smoothing (ms)", "lifter", lifter, 0.3f, 6.0f);
        }

        b.section("Output");
        b.addFloat("Report every (ms, 0 = off)", "report", report_ms, 0.0f, 10000.0f);

        b.section("Appearance");
        this->themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }

    // ------------------------------------------------------------------ presets
    void savePreset(StateWriter& w) {
        w.msg("st", {st});
        w.msg("cents", {cents});
        w.msg("formant", {formant_st});
        w.msg("preserve", {preserve ? 1.0f : 0.0f});
        w.msg("mix", {mix});
        w.msg("glide", {glide});
        if (Kind == kPsola) {
            w.msg("f0", {f0});
            w.msg("target", {target});
        }
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s, argc, argv); }
    void presetOutput() { emitState(); }

    // ------------------------------------------------------------------ output
    int ctrlOutlet() const { return hdr.sigoutlets; }

    void emitList(const char* sel, const std::vector<float>& v) {
        std::vector<t_atom> a(v.size());
        for (size_t i = 0; i < v.size(); ++i) SETFLOAT(&a[i], v[i]);
        this->outletAnything(ctrlOutlet(), gensym(sel), static_cast<int>(a.size()), a.data());
    }

    void emitState() {
        const float lat = static_cast<float>(latency_samples.load());
        emitList("latency", {lat, static_cast<float>(1000.0 * lat / sr)});
        emitList("channels", {static_cast<float>(nch)});
        emitList("st", {st + cents * 0.01f});
        emitList("ratio", {ratio()});
        if (Kind == kPsola) emitPitch();
    }

    void emitPitch() {
        if (!active) return;
        std::vector<float> f;
        std::vector<float> v;
        for (auto& voice : active->voices) {
            pitch::Info info;
            voice->getInfo(info);
            f.push_back(info.voiced ? info.f0 : 0.0f);
            v.push_back(info.voiced ? 1.0f : 0.0f);
        }
        emitList("f0", f);
    }

    static void onInfoTick(GrPitch* self) {
        gramsci::StateLock lk(self->stateMutex());
        const float lat = static_cast<float>(self->latency_samples.load());
        self->emitList("latency", {lat, static_cast<float>(1000.0 * lat / self->sr)});
        self->emitList("channels", {static_cast<float>(self->nch)});
        self->repaint(gramsci::LAYER_ALL);
    }

    static void onRebuildTick(GrPitch* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->rebuild_wanted) self->rebuild();
    }

    static void onReportTick(GrPitch* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->report_ms <= 0.0f) return;
        if (Kind == kPsola) self->emitPitch();
        clock_delay(self->report_clock, self->report_ms);
    }

    static void onGuiTick(GrPitch* self) {
        gramsci::StateLock lk(self->stateMutex());
        const float pk = self->peak.exchange(0.0f, std::memory_order_relaxed);
        const float fall = self->shown_peak * 0.8f;
        const float next = std::max(pk, fall < 1e-4f ? 0.0f : fall);
        if (std::fabs(next - self->shown_peak) > 0.004f || (Kind == kPsola && self->active)) {
            self->shown_peak = next;
            self->repaint(gramsci::LAYER_MAIN);
        }
        clock_delay(self->gui_clock, 1000.0 / static_cast<double>(self->guiFps()));
    }

    // ------------------------------------------------------------------ drawing
    const char* modeName() const {
        switch (cfg.mode) {
            case pitch::Mode::Wsola: return "wsola";
            case pitch::Mode::Pv: return "pv";
            case pitch::Mode::Psola: return "psola";
            default: return "delay";
        }
    }

    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        const float cy = H * 0.5f - 1.0f;
        const float fs = 10.0f;
        // mode
        const std::string mode = modeName();
        g.setColor(c_dim);
        this->drawTextCY(g, mode, 8.0f, cy, 46.0f, fs - 1.0f);
        // the shift
        const float total = st + cents * 0.01f;
        char buf[48];
        std::snprintf(buf, sizeof buf, "%+.2f st", static_cast<double>(total));
        const float x0 = 8.0f + this->textWidth(mode, fs - 1.0f) + 10.0f;
        g.setColor(std::fabs(total) < 0.005f && std::fabs(formant_st) < 0.005f ? c_dim : c_accent);
        this->drawTextCY(g, buf, x0, cy, 80.0f, fs + 1.0f);
        std::snprintf(buf, sizeof buf, "x%.3f", static_cast<double>(ratio()));
        const float x1 = x0 + this->textWidth("+00.00 st", fs + 1.0f) + 8.0f;
        g.setColor(c_text);
        if (x1 + this->textWidth(buf, fs) < W - 6.0f) this->drawTextCY(g, buf, x1, cy, 60.0f, fs);
        // the right side: f0 of the voice, or the latency
        std::string right;
        if (Kind == kPsola && active && !active->voices.empty()) {
            pitch::Info info;
            active->voices[0]->getInfo(info);
            if (info.voiced) std::snprintf(buf, sizeof buf, "%.0f Hz", static_cast<double>(info.f0));
            else std::snprintf(buf, sizeof buf, "--");
            right = buf;
        } else {
            std::snprintf(buf, sizeof buf, "%.0f ms", 1000.0 * latency_samples.load() / sr);
            right = buf;
        }
        const float rw = this->textWidth(right, fs - 1.0f);
        if (x1 + this->textWidth("x0.000", fs) + rw + 14.0f < W) {
            g.setColor(c_dim);
            this->drawTextCY(g, right, W - rw - 8.0f, cy, rw + 4.0f, fs - 1.0f);
        }
        // level
        const float lw = (W - 12.0f) * std::clamp(shown_peak, 0.0f, 1.0f);
        g.setColor(c_border);
        g.fillRect(6.0f, H - 5.0f, W - 12.0f, 2.0f);
        if (lw > 0.5f) {
            g.setColor(shown_peak >= 1.0f ? c_clip : c_meter);
            g.fillRect(6.0f, H - 5.0f, lw, 2.0f);
        }
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    // a vertical drag changes the semitones (0.1 per pixel); a click on the readout does nothing else
    void mousePressed(float, float y, int, int) {
        dragging = true;
        drag_y = y;
        drag_st = st;
    }
    void mouseDragged(float, float y, float, float, int) {
        if (!dragging) return;
        this->beginEdit();
        gramsci::StateLock lk(stateMutex());
        st = std::clamp(std::round((drag_st + (drag_y - y) * 0.1f) * 100.0f) / 100.0f, -48.0f, 48.0f);
        repaint(gramsci::LAYER_ALL);
    }
    void mouseReleased(float, float, int) { dragging = false; }

private:
    t_atom scratch_atom_;
};

extern "C" void setup_gr0x2eshift_tilde(void) {
    GrPitch<kShift>::registerClass("gr.shift~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
}
extern "C" void setup_gr0x2eshift0x7e(void) { setup_gr0x2eshift_tilde(); }
