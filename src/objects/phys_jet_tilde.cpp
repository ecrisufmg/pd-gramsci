/**
 * @file phys_jet_tilde.cpp
 * @brief gr.phys.jet~ - the player of a flute, on its own: breath, lips and air jet
 *
 * Patch the left outlet into the left inlet of a resonator (gr.phys.bore~) to build an instrument.
 * The cord does not carry sound: it carries the breath and the embouchure (gr_jet_link.h), and the
 * resonator computes the jet and the air column together, sample by sample. The note is that of the
 * resonator; the jet adapts to it. The right outlet is the breath noise, for one-way use.
 *
 * Inlet 0: signal added to the breath pressure, and messages:
 *          instrument <name>, pressure <0..1.5>, jet <0.4..2>, offset <0..2.5>, bright <0..1>,
 *          noise <0..3>, roll <-1..1> (the flute turned in or out), vib_rate <Hz>, vib_depth <0..1>, gain <v>, stop, clear
 * Outlet 0: link to a resonator (multichannel)
 * Outlet 1: breath noise (audio)
 *
 * Instruments (embouchures): those of gr.phys.flute~
 */

#include "gr_jet_link.h"
#include "gr_phys_box.h"
#include "gr_wind.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace wind = gramsci::phys::wind;
namespace jl = gramsci::phys::wind::jetlink;

class GrPhysJet : public gramsci::phys::Box<GrPhysJet> {
public:
    static constexpr const char* kName = "gr.phys.gen.jet~";
    static constexpr const char* kSummarySample = "  recorder_alto  p 0.00";

    wind::FluteParams prm;
    int instrument = 0;
    double roll = 0.0;       // -1 turned towards the player .. +1 away
    double gain = 1.0;
    double sr = 44100.0;
    int block = 64;
    t_sample* in_vec = nullptr;
    t_sample* link_vec = nullptr;
    t_sample* noise_vec = nullptr;
    wind::Lowpass smooth;
    wind::Vibrato vib;
    wind::Turbulence turb;
    wind::Peak band;
    // the embouchure as it sounds: it glides to the new value instead of stepping
    enum { kDelayNow, kOffsetNow, kDriveNow, kNoiseNow, kCutoffNow, kMouthNow, kGlides };
    double now[kGlides] = {};
    double glide = 1.0;
    bool primed = false;

    void setup(const gramsci::ArgParser& p) {
        sr = sys_getsr() > 0 ? sys_getsr() : 44100.0;
        prm = wind::FluteParams{};
        prm.pressure = 0.0;      // silent until the player blows
        turb.rng.seed(0x9E7A0001u);
        prepare();
        parseCreation(
            [&](int, const t_atom& a) {
                if (a.a_type == A_SYMBOL) selectByName(a.a_w.w_symbol->s_name);
            },
            [&](const std::string& key, int argc, t_atom* argv) { setParam(key, argc, argv); });
        boxSetup(p);
        portsInit(2);
        addMessageInlet();
    }

    void prepare() {
        smooth.set(25.0, sr);
        band.set(std::min(3500.0, 0.4 * sr), 0.8, 12.0, sr);
        glide = 1.0 - std::exp(-1.0 / (0.02 * sr));
    }

    void dspSetup(t_signal** sp) {
        gramsci::StateLock lk(this->stateMutex());
        const double rate = sp[0]->s_sr > 0 ? static_cast<double>(sp[0]->s_sr) : 44100.0;
        if (rate != sr) {
            sr = rate;
            prepare();
        }
        block = sp[0]->s_n;
        signal_setmultiout(&sp[1], jl::kChannels);
        signal_setmultiout(&sp[2], 1);
        in_vec = sp[0]->s_vec;
        link_vec = sp[1]->s_vec;
        noise_vec = sp[2]->s_vec;
        dsp_add(&GrPhysJet::performCallback, 1, this);
    }

    static t_int* performCallback(t_int* w) {
        reinterpret_cast<GrPhysJet*>(w[1])->perform();
        return w + 2;
    }

    void perform() {
        const auto& pr = wind::flutePresets()[instrument];
        // turning the flute in covers more of the mouth hole: the tube acts longer (flatter), the lips
        // come closer to the edge, the jet aims further into the hole and the sound gets darker
        const double delay = wind::JetDrive::kDelay * pr.jet / 0.125 * prm.jet * (1.0 + 0.03 * roll);
        const double offset = wind::JetDrive::kOffset * pr.offset / 0.28 * prm.offset * (1.0 - 0.2 * roll);
        const double drive = wind::JetDrive::kGain * pr.gain / 2.6;
        const double mouth = -0.008 * roll;      // metres added to the tube
        const double noise = prm.noise * pr.noise;
        const double cutoff =
            wind::JetDrive::kCutoff * pr.cutoff / 3200.0 * (0.6 + 0.8 * prm.bright) * (1.0 + 0.03 * roll);
        const double target[kGlides] = {delay, offset, drive, noise, cutoff, mouth};
        if (!primed) {
            std::copy(target, target + kGlides, now);
            primed = true;
        }
        const int n = block;
        for (int i = 0; i < n; ++i) {
            // read before writing: an outlet may share memory with the inlet
            const double mod = static_cast<double>(in_vec[i]);
            const double v = vib.next(prm.vibRate, sr);
            double breath = smooth.process(std::clamp(prm.pressure + mod, 0.0, 1.5));
            breath *= 1.0 + prm.vibDepth * 0.18 * v;
            const double hiss = band.process(turb.white());
            for (int k = 0; k < kGlides; ++k) now[k] += glide * (target[k] - now[k]);

            jl::write(link_vec, n, jl::kTagChannel, i, jl::kTag / jl::kScale);
            jl::write(link_vec, n, jl::kBreath, i, breath);
            jl::write(link_vec, n, jl::kJet, i, now[kDelayNow]);
            jl::write(link_vec, n, jl::kOffset, i, now[kOffsetNow]);
            jl::write(link_vec, n, jl::kGain, i, now[kDriveNow]);
            jl::write(link_vec, n, jl::kNoise, i, now[kNoiseNow]);
            jl::write(link_vec, n, jl::kCutoff, i, now[kCutoffNow]);
            jl::write(link_vec, n, jl::kMouth, i, now[kMouthNow]);
            noise_vec[i] = static_cast<t_sample>(gramsci::phys::softLimit(
                static_cast<float>(0.06 * now[kNoiseNow] * breath * hiss * gain), 0.92f));
        }
    }

    bool selectByName(const char* name) {
        if (name && name[0] == '@') ++name;
        const auto& list = wind::flutePresets();
        for (size_t i = 0; i < list.size(); ++i) {
            if (std::strcmp(list[i].name, name) == 0) {
                instrument = static_cast<int>(i);
                return true;
            }
        }
        pd_error(&this->hdr.pd, "%s: unknown instrument '%s'", kName, name);
        return false;
    }

    bool setParam(const std::string& key, int argc, t_atom* argv) {
        const bool num = argc >= 1 && argv[0].a_type == A_FLOAT;
        const double v = num ? static_cast<double>(atom_getfloat(argv)) : 0.0;
        using gramsci::phys::clampd;
        if (key == "instrument") {
            if (num)          // the panel sends the index
                instrument = std::clamp(static_cast<int>(v), 0, static_cast<int>(wind::flutePresets().size()) - 1);
            else if (argc >= 1)
                selectByName(atom_getsymbol(argv)->s_name);
        }
        else if (key == "pressure") { if (num) prm.pressure = clampd(v, 0.0, 1.5); }
        else if (key == "jet") { if (num) prm.jet = clampd(v, 0.4, 2.0); }
        else if (key == "offset") { if (num) prm.offset = clampd(v, 0.0, 2.5); }
        else if (key == "bright") { if (num) prm.bright = clampd(v, 0.0, 1.0); }
        else if (key == "noise") { if (num) prm.noise = clampd(v, 0.0, 3.0); }
        else if (key == "roll") { if (num) roll = clampd(v, -1.0, 1.0); }
        else if (key == "vib_rate") { if (num) prm.vibRate = clampd(v, 0.0, 12.0); }
        else if (key == "vib_depth") { if (num) prm.vibDepth = clampd(v, 0.0, 1.0); }
        else if (key == "gain" || key == "amp") { if (num) gain = std::max(0.0, v); }
        else if (key == "stop") prm.pressure = 0.0;
        else if (key == "clear" || key == "panic") {
            prm.pressure = 0.0;
            smooth.reset();
            band.reset();
        }
        else return false;
        repaint(gramsci::LAYER_MAIN);
        return true;
    }

    void declareProperties(PropertyBuilder& b) {
        std::vector<const char*> names;
        for (const auto& pr : wind::flutePresets()) names.push_back(pr.name);
        b.section("Embouchure");
        b.addCombo("Instrument", "instrument", instrument, names);
        b.section("Playing");
        b.addFloat("Breath pressure (0.5 normal, above 1 it overblows)", "pressure",
                   static_cast<float>(prm.pressure), 0.0f, 1.5f);
        b.addFloat("Jet length, lips to edge", "jet", static_cast<float>(prm.jet), 0.4f, 2.0f);
        b.addFloat("Edge offset (even harmonics)", "offset", static_cast<float>(prm.offset), 0.0f, 2.5f);
        b.addFloat("Roll (-1 turned in, +1 out)", "roll", static_cast<float>(roll), -1.0f, 1.0f);
        b.addFloat("Brightness", "bright", static_cast<float>(prm.bright), 0.0f, 1.0f);
        b.addFloat("Noise", "noise", static_cast<float>(prm.noise), 0.0f, 3.0f);
        b.addFloat("Vibrato rate (Hz)", "vib_rate", static_cast<float>(prm.vibRate), 0.0f, 12.0f);
        b.addFloat("Vibrato depth", "vib_depth", static_cast<float>(prm.vibDepth), 0.0f, 1.0f);
        b.section("Output");
        b.addFloat("Gain of the noise outlet", "gain", static_cast<float>(gain), 0.0f, 8.0f);
        b.section("Appearance");
        themeProperty(b);
    }

    void summary(char* o, size_t n) const {
        std::snprintf(o, n, "  %s  p %.2f", wind::flutePresets()[instrument].name, prm.pressure);
    }
};

namespace {
void registerJet() {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysJet::registerClass("gr.phys.gen.jet~", true, CLASS_DEFAULT | CLASS_MULTICHANNEL);
    GrPhysJet::registerAlias("gr.phys.jet~");
}
}  // namespace

extern "C" void setup_gr0x2ephys0x2egen0x2ejet_tilde(void) { registerJet(); }
extern "C" void setup_gr0x2ephys0x2egen0x2ejet0x7e(void) { registerJet(); }
extern "C" void setup_gr0x2ephys0x2ejet_tilde(void) { registerJet(); }
extern "C" void setup_gr0x2ephys0x2ejet0x7e(void) { registerJet(); }
