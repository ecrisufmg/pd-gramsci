/**
 * @file phys_freereed_tilde.cpp
 * @brief gr.phys.freereed~ - free reeds (accordion, bandoneon, harmonica)
 *
 * Metal tongues swinging through slots, sustained by the inertia of the air that feeds
 * them (model in gr_wind.h). No pipe: the pitch is the tongue's. Instruments with two or
 * three reeds per note beat (musette) or sound in octaves (bandoneon).
 *
 * Inlet 0: signal added to the bellows or breath pressure, and messages:
 *          instrument <name>, freq <Hz>, note <midi>, play <midi> [pressure],
 *          pressure <0..1.5>, detune <0..4>, bend <semitones>, cup <0..1>, bright <0..1>,
 *          noise <0..3>, vib_rate <Hz>, vib_depth <0..1>, gain <v>, stop, clear
 * Inlet 1: float frequency in Hz
 * Outlet 0: audio
 *
 * Instruments: accordion musette accordion_bassoon bandoneon harmonica blues_harp harmonium
 *              melodica
 */

#include "gr_wind_box.h"

#include <array>

namespace {

namespace wind = gramsci::phys::wind;

struct FreeReedTraits {
    using Voice = wind::FreeReedVoice;
    using Params = wind::FreeReedParams;
    using Preset = wind::FreeReedPreset;
    static constexpr const char* kName = "gr.phys.freereed~";
    static const auto& presets() { return wind::freeReedPresets(); }
    static const auto& fields() {
        static const std::array<wind::Field<Params>, 8> f = {{
            {"pressure", "Bellows or breath pressure", &Params::pressure, 0.0, 1.5},
            {"detune", "Detuning between reeds (1 = instrument)", &Params::detune, 0.0, 4.0},
            {"bend", "Bend (semitones)", &Params::bend, -3.0, 3.0},
            {"cup", "Hand cup (harmonica)", &Params::cup, 0.0, 1.0},
            {"bright", "Brightness", &Params::bright, 0.0, 1.0},
            {"noise", "Noise", &Params::noise, 0.0, 3.0},
            {"vib_rate", "Vibrato rate (Hz)", &Params::vibRate, 0.0, 12.0},
            {"vib_depth", "Vibrato depth", &Params::vibDepth, 0.0, 1.0},
        }};
        return f;
    }
    static double freqForLength(const Preset& p, double metres) {
        (void)p;
        (void)metres;
        return 0.0;
    }
    static void start(Voice& v) { v.kick(); }
    static double process(Voice& v, double breath) { return v.process(breath); }
};

}  // namespace

using GrPhysFreeReed = wind::WindObject<FreeReedTraits>;

extern "C" void setup_gr0x2ephys0x2efreereed_tilde(void) {
    static bool done = false;
    if (done) return;
    done = true;
    GrPhysFreeReed::registerClass("gr.phys.freereed~", true, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2ephys0x2efreereed0x7e(void) { setup_gr0x2ephys0x2efreereed_tilde(); }
