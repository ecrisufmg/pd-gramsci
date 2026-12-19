/**
 * @file phys_flute_tilde.cpp
 * @brief gr.phys.flute~ - air-jet instruments (flutes, flue pipes)
 *
 * An air jet striking an edge at the end of a pipe (model in gr_wind.h). Blowing harder
 * shortens the time the jet takes to reach the edge: the pitch rises a little and then the
 * pipe overblows to the octave (a stopped pipe jumps to the twelfth).
 *
 * Inlet 0: signal added to the breath pressure, and messages:
 *          instrument <name>, freq <Hz>, note <midi>, play <midi> [pressure], length <m>,
 *          pressure <0..1.5>, jet <0.4..2>, offset <0..2.5>, bright <0..1>, noise <0..3>,
 *          vib_rate <Hz>, vib_depth <0..1>, gain <v>, stop, clear
 * Inlet 1: float frequency in Hz
 * Outlet 0: audio
 *
 * Instruments: flute piccolo alto_flute bass_flute recorder recorder_alto shakuhachi panpipe
 *              organ_flute
 */

#include "gr_wind_box.h"

#include <array>

namespace {

namespace wind = gramsci::phys::wind;

struct FluteTraits {
    using Voice = wind::FluteVoice;
    using Params = wind::FluteParams;
    using Preset = wind::FlutePreset;
    static constexpr const char* kName = "gr.phys.flute~";
    static const auto& presets() { return wind::flutePresets(); }
    static const auto& fields() {
        static const std::array<wind::Field<Params>, 7> f = {{
            {"pressure", "Breath pressure (0.5 normal, above 1 it overblows)", &Params::pressure, 0.0, 1.5},
            {"jet", "Jet length, lips to edge", &Params::jet, 0.4, 2.0},
            {"offset", "Edge offset (even harmonics)", &Params::offset, 0.0, 2.5},
            {"bright", "Brightness", &Params::bright, 0.0, 1.0},
            {"noise", "Noise", &Params::noise, 0.0, 3.0},
            {"vib_rate", "Vibrato rate (Hz)", &Params::vibRate, 0.0, 12.0},
            {"vib_depth", "Vibrato depth", &Params::vibDepth, 0.0, 1.0},
        }};
        return f;
    }
    static double freqForLength(const Preset& p, double metres) {
        return metres > 0.0 ? wind::kSoundSpeed / ((p.stopped ? 4.0 : 2.0) * metres) : 0.0;
    }
    static void start(Voice& v) { (void)v; }
    static double process(Voice& v, double breath) { return v.process(breath, 0.0); }
};

}  // namespace

using GrPhysFlute = wind::WindObject<FluteTraits>;

extern "C" void setup_gr0x2ephys0x2eflute_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysFlute::registerClass("gr.phys.flute~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2eflute0x7e(void) { setup_gr0x2ephys0x2eflute_tilde(); }
